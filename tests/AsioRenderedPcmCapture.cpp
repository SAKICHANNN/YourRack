#include "AsioRenderedPcmCapture.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>

namespace aura::test
{
namespace
{
std::atomic<AsioRenderedPcmCapture*> selected{nullptr};
static_assert(std::atomic<AsioRenderedPcmCapture*>::is_always_lock_free);
static_assert(std::endian::native == std::endian::little && sizeof(float) == 4
              && std::numeric_limits<float>::is_iec559);
constexpr size_t absentSlot = size_t(-1);
constexpr uint64_t maximumBytes = 96ull * 1024 * 1024;
bool supportedType(int32_t type) noexcept { return type == 18 || type == 19; }
DWORD lastError() noexcept { const auto code = GetLastError(); return code ? code : ERROR_GEN_FAILURE; }
DWORD writeAll(HANDLE file, const void* data, size_t bytes) noexcept
{
    const auto* next = static_cast<const std::byte*>(data);
    while (bytes)
    {
        const auto count = static_cast<DWORD>((std::min)(bytes, size_t(1024 * 1024)));
        DWORD written = 0;
        if (!WriteFile(file, next, count, &written, nullptr)) return lastError();
        if (written != count) return ERROR_WRITE_FAULT;
        next += written; bytes -= written;
    }
    return ERROR_SUCCESS;
}
DWORD closeFile(HANDLE file, DWORD error) noexcept
{
    if (!error && !FlushFileBuffers(file)) error = lastError();
    if (!CloseHandle(file) && !error) error = lastError();
    return error;
}
DWORD writeNew(const std::filesystem::path& path, const void* data, size_t bytes)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return lastError();
    return closeFile(file, writeAll(file, data, bytes));
}
template<class T> bool pairPresent(const T* const planes[2]) noexcept
{ return planes && planes[0] && planes[1]; }
}

AsioRenderedPcmCapture::AsioRenderedPcmCapture(uint32_t rate, uint32_t frames, uint32_t seconds,
    int32_t expectedInputType, int32_t expectedOutputType) noexcept
    : selectedRate(rate), blockFrames(frames), requestedSeconds(seconds),
      selectedInputType(expectedInputType), selectedOutputType(expectedOutputType)
{
    if (rate != 48000 || !frames || frames > 8192 || !seconds || seconds > 32
        || !supportedType(expectedInputType) || !supportedType(expectedOutputType))
    { failPreparation(ERROR_INVALID_PARAMETER, "Unsupported diagnostic geometry; require 48000 Hz, 1..8192 frames, 1..32 seconds and native types 18/19."); return; }
    const uint64_t capacity = (uint64_t(seconds + 3) * rate + frames - 1) / frames + 32;
    const uint64_t samples = capacity * frames;
    const uint64_t storage = capacity * sizeof(Block) + samples * 32;
    if (storage > maximumBytes || samples > (std::numeric_limits<size_t>::max)() / 4)
    { failPreparation(ERROR_NOT_ENOUGH_MEMORY, "Diagnostic storage exceeds the fixed 96 MiB bound."); return; }
    try
    {
        // resize value-initializes and touches every retained sample/record page
        // on the cold owner. Hooks never construct or grow storage.
        records.resize(static_cast<size_t>(capacity));
        for (size_t channel = 0; channel < 2; ++channel)
        {
            raw[channel].resize(static_cast<size_t>(samples) * 4);
            encoded[channel].resize(static_cast<size_t>(samples) * 4);
            decoded[channel].resize(static_cast<size_t>(samples));
            rendered[channel].resize(static_cast<size_t>(samples));
        }
    }
    catch (...)
    { failPreparation(ERROR_NOT_ENOUGH_MEMORY, "Cannot allocate bounded native rendered-route diagnostic storage."); return; }
    LARGE_INTEGER value{};
    if (QueryPerformanceFrequency(&value) && value.QuadPart > 0) frequency = uint64_t(value.QuadPart);
    else timingUnavailable = true;
}
AsioRenderedPcmCapture::~AsioRenderedPcmCapture() { unbind(); }
void AsioRenderedPcmCapture::failPreparation(DWORD error, const char* message) noexcept
{ preparationError = error; if (!problem) problem = message; }
bool AsioRenderedPcmCapture::bind() noexcept
{
    if (!available() || bound || everBound || exportAttempted) return false;
    AsioRenderedPcmCapture* empty = nullptr;
    if (!selected.compare_exchange_strong(empty, this, std::memory_order_release, std::memory_order_relaxed))
    { if (!problem) problem = "Another diagnostic collector is already bound."; return false; }
    bound = everBound = true;
    return true;
}
void AsioRenderedPcmCapture::unbind() noexcept
{
    if (!bound) return;
    auto* self = this;
    if (!selected.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel))
    { pairingError = true; if (!problem) problem = "Diagnostic collector binding changed unexpectedly."; }
    bound = false;
}
void AsioRenderedPcmCapture::observe(const void* const inputRaw[2], const float* const inputDecoded[2],
    const float* const outputRendered[2], const void* const outputEncoded[2], uint32_t frames,
    uint32_t inputBytes, uint32_t outputBytes, int32_t inputType, int32_t outputType,
    long index, bool discarded, bool decodeOkay, bool inputAccepted, bool renderOkay, bool encodeOkay) noexcept
{
    ++beforeCount;
    if (pending) pairingError = true;
    pending = true; pendingSlot = absentSlot;
    if (used == records.size()) { overflow = true; return; }
    pendingSlot = used++;
    auto& block = records[pendingSlot];
    block.ordinal = beforeCount - 1; block.frameOffset = uint64_t(pendingSlot) * blockFrames;
    block.frames = frames; block.inputBytes = inputBytes; block.outputBytes = outputBytes;
    block.inputType = inputType; block.outputType = outputType; block.index = int32_t(index);
    block.discarded = discarded; block.decodeOkay = decodeOkay; block.inputAccepted = inputAccepted;
    block.renderOkay = renderOkay; block.encodeOkay = encodeOkay;
    block.geometryOkay = frames == blockFrames && inputBytes == 4 && outputBytes == 4
        && inputType == selectedInputType && outputType == selectedOutputType && (index == 0 || index == 1);
    if (pendingSlot==0) initialGeometry.store(block.geometryOkay ? 1u : 2u,std::memory_order_release);
    if (!block.geometryOkay) { geometryError = true; return; }
    LARGE_INTEGER value{};
    if (QueryPerformanceCounter(&value)) block.copyBeginQpc = value.QuadPart; else timingUnavailable = true;
    const auto offset = pendingSlot * blockFrames;
    const auto byteOffset = offset * 4, bytes = size_t(blockFrames) * 4;
    block.rawCopied = pairPresent(inputRaw);
    block.decodedCopied = decodeOkay && pairPresent(inputDecoded);
    block.renderedCopied = renderOkay && pairPresent(outputRendered);
    block.encodedCopied = encodeOkay && pairPresent(outputEncoded);
    if (!block.rawCopied || (decodeOkay && !block.decodedCopied)
        || (renderOkay && !block.renderedCopied) || (encodeOkay && !block.encodedCopied)) pointerError = true;
    for (size_t channel = 0; channel < 2; ++channel)
    {
        if (block.rawCopied) std::memcpy(raw[channel].data() + byteOffset, inputRaw[channel], bytes);
        if (block.decodedCopied) std::memcpy(decoded[channel].data() + offset, inputDecoded[channel], bytes);
        if (block.renderedCopied) std::memcpy(rendered[channel].data() + offset, outputRendered[channel], bytes);
        if (block.encodedCopied) std::memcpy(encoded[channel].data() + byteOffset, outputEncoded[channel], bytes);
    }
    if (QueryPerformanceCounter(&value)) block.copyEndQpc = value.QuadPart; else timingUnavailable = true;
    if (block.copyBeginQpc <= 0 || block.copyEndQpc < block.copyBeginQpc) timingUnavailable = true;
}
void AsioRenderedPcmCapture::finish(bool submitted) noexcept
{
    ++finishCount;
    if (submitted) ++submittedCount; else ++failedSubmissionCount;
    if (!pending) { pairingError = true; return; }
    if (pendingSlot != absentSlot)
    {
        auto& block = records[pendingSlot];
        block.finished = true; block.submitted = submitted;
        if (submitted && (!block.decodeOkay || !block.inputAccepted || !block.renderOkay || !block.encodeOkay)) pairingError = true;
    }
    pending = false; pendingSlot = absentSlot;
}
std::span<const std::byte> AsioRenderedPcmCapture::rawInput(size_t channel) const noexcept
{ return channel < 2 ? std::span<const std::byte>(raw[channel].data(), used * blockFrames * 4) : std::span<const std::byte>{}; }
std::span<const float> AsioRenderedPcmCapture::decodedInput(size_t channel) const noexcept
{ return channel < 2 ? std::span<const float>(decoded[channel].data(), used * blockFrames) : std::span<const float>{}; }
std::span<const float> AsioRenderedPcmCapture::renderedOutput(size_t channel) const noexcept
{ return channel < 2 ? std::span<const float>(rendered[channel].data(), used * blockFrames) : std::span<const float>{}; }
std::span<const std::byte> AsioRenderedPcmCapture::encodedOutput(size_t channel) const noexcept
{ return channel < 2 ? std::span<const std::byte>(encoded[channel].data(), used * blockFrames * 4) : std::span<const std::byte>{}; }

DWORD AsioRenderedPcmCapture::exportFiles(const std::filesystem::path& directory) noexcept
{
    if (bound) return ERROR_BUSY;
    if (exportAttempted) return ERROR_ALREADY_EXISTS;
    exportAttempted = true;
    HANDLE summaryFile = INVALID_HANDLE_VALUE;
    try
    {
        if (!directory.is_absolute() || !std::filesystem::is_directory(directory)) return ERROR_INVALID_PARAMETER;
        summaryFile = CreateFileW((directory / L"summary.json").c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                 nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (summaryFile == INVALID_HANDLE_VALUE) return lastError();
        DWORD exportError = ERROR_SUCCESS;
        if (available())
        {
            for (size_t channel = 0; channel < 2 && !exportError; ++channel)
            {
                const auto suffix = channel ? L"-right" : L"-left";
                const auto store = [&](const std::wstring& name, const void* data, size_t bytes)
                { if (!exportError) exportError = writeNew(directory / name, data, bytes); };
                const auto input = rawInput(channel), output = encodedOutput(channel);
                const auto decodedPcm = decodedInput(channel), renderedPcm = renderedOutput(channel);
                store(std::wstring(L"raw") + suffix + L".bin", input.data(), input.size_bytes());
                store(std::wstring(L"decoded") + suffix + L".f32", decodedPcm.data(), decodedPcm.size_bytes());
                store(std::wstring(L"rendered") + suffix + L".f32", renderedPcm.data(), renderedPcm.size_bytes());
                store(std::wstring(L"encoded") + suffix + L".bin", output.data(), output.size_bytes());
            }
        }
        std::ostringstream csv;
        csv << "block,frameOffset,frames,index,inputBytes,outputBytes,inputType,outputType,copyBeginQpc,copyEndQpc,discarded,decodeOkay,acquiredInputValid,inputAccepted,renderOkay,encodeOkay,geometryOkay,rawCopied,decodedCopied,renderedCopied,encodedCopied,finished,submitted\n";
        uint64_t acquiredFrames = 0;
        bool retainedPaired = true;
        for (const auto& block : blocks())
        {
            acquiredFrames += block.acquiredInputValid() ? blockFrames : 0;
            retainedPaired &= block.finished;
            csv << block.ordinal << ',' << block.frameOffset << ',' << block.frames << ',' << block.index << ','
                << block.inputBytes << ',' << block.outputBytes << ',' << block.inputType << ',' << block.outputType << ','
                << block.copyBeginQpc << ',' << block.copyEndQpc << ',' << block.discarded << ',' << block.decodeOkay << ','
                << block.acquiredInputValid() << ',' << block.inputAccepted << ',' << block.renderOkay << ',' << block.encodeOkay << ','
                << block.geometryOkay << ',' << block.rawCopied << ',' << block.decodedCopied << ',' << block.renderedCopied << ','
                << block.encodedCopied << ',' << block.finished << ',' << block.submitted << '\n';
        }
        const auto csvText = csv.str();
        if (!exportError) exportError = writeNew(directory / L"blocks.csv", csvText.data(), csvText.size());
        const bool paired = available() && everBound && !overflow && !pairingFailed() && !geometryError && !pointerError
            && used > 0 && used == beforeCount && finishCount == beforeCount && retainedPaired;
        const bool coverage = acquiredFrames >= uint64_t(selectedRate) * requestedSeconds;
        std::ostringstream json;
        json << std::boolalpha
             << "{\"schema\":\"aura-asio-rendered-pcm-v1\",\"diagnosticAvailable\":" << available()
             << ",\"status\":\"" << (!available() ? "diagnostic-unavailable" : exportError || !paired ? "incomplete" : failedSubmissionCount ? "recorded-with-failed-submission" : coverage ? "recorded" : "recorded-partial-window") << '"'
             << ",\"preparationError\":" << preparationError << ",\"exportError\":" << exportError
             << ",\"diagnosticIssue\":\"" << issue() << '"'
             << ",\"sampleRate\":" << selectedRate << ",\"framesPerBlock\":" << blockFrames
             << ",\"requestedSeconds\":" << requestedSeconds << ",\"inputNativeType\":" << selectedInputType
             << ",\"outputNativeType\":" << selectedOutputType << ",\"inputBytesPerSample\":4,\"outputBytesPerSample\":4"
             << ",\"capacityBlocks\":" << records.size() << ",\"retainedBlocks\":" << used
             << ",\"retainedFrames\":" << uint64_t(used) * blockFrames
             << ",\"observedBlocks\":" << beforeCount << ",\"finishedBlocks\":" << finishCount
             << ",\"submittedBlocks\":" << submittedCount << ",\"failedSubmissions\":" << failedSubmissionCount
             << ",\"acquiredInputFrames\":" << acquiredFrames << ",\"qpcFrequency\":" << frequency
             << ",\"overflow\":" << overflow << ",\"pairingError\":" << pairingFailed()
             << ",\"geometryError\":" << geometryError << ",\"pointerError\":" << pointerError
             << ",\"timingUnavailable\":" << timingUnavailable << ",\"allObservedRetainedAndPaired\":" << paired
             << ",\"requestedAcquiredFrameCoverage\":" << coverage
             << ",\"rawEncoding\":\"Native reported input representation, little-endian planar, four bytes per sample\""
             << ",\"decodedEncoding\":\"IEEE-float32-little-endian-planar\",\"renderedEncoding\":\"IEEE-float32-little-endian-planar\""
             << ",\"encodedEncoding\":\"Native reported output representation, little-endian planar, four bytes per sample\""
             << ",\"filePlanes\":[\"raw-left.bin\",\"raw-right.bin\",\"decoded-left.f32\",\"decoded-right.f32\",\"rendered-left.f32\",\"rendered-right.f32\",\"encoded-left.bin\",\"encoded-right.bin\"]"
             << ",\"claimLimit\":\"Same accepted host callback lease only. Raw input snapshot, replacement-or-decoded input, post-fade rendered float and pre-outputReady native output share each record. Copied bytes are not valid stage results unless their flags allow it; discarded initial input is never acquired-valid. Submitted means adapter receipt only; failed receipts may have been silenced after the retained encoded image. Host QPC copy brackets are not ASIO sample timestamps, measured latency, hardware presentation or acoustic proof. Frame coverage is not elapsed-time or continuity qualification.\"}\n";
        const auto jsonText = json.str();
        const auto summaryError = closeFile(summaryFile, writeAll(summaryFile, jsonText.data(), jsonText.size()));
        summaryFile = INVALID_HANDLE_VALUE;
        return exportError ? exportError : summaryError;
    }
    catch (...)
    {
        if (summaryFile != INVALID_HANDLE_VALUE) CloseHandle(summaryFile);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

void observeAsioRenderedPcm(const void* const raw[2], const float* const decoded[2],
    const float* const rendered[2], const void* const encoded[2], uint32_t frames,
    uint32_t inputBytes, uint32_t outputBytes, int32_t inputType, int32_t outputType,
    long index, bool discarded, bool decodeOkay, bool inputAccepted, bool renderOkay, bool encodeOkay) noexcept
{
    if (auto* capture = selected.load(std::memory_order_acquire))
        capture->observe(raw, decoded, rendered, encoded, frames, inputBytes, outputBytes,
                         inputType, outputType, index, discarded, decodeOkay, inputAccepted, renderOkay, encodeOkay);
}
void finishAsioRenderedPcm(bool submitted) noexcept
{ if (auto* capture = selected.load(std::memory_order_acquire)) capture->finish(submitted); }
}
