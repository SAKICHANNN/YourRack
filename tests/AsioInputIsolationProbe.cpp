#include "transport/AsioOutput.h"
#include <objbase.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <vector>

// Deliberately narrow real-device diagnostic, never a normal app or CTest path.
// All recording storage is allocated/touched before opening the driver. The
// callback only copies into it; output is always zero, including input faults.
namespace
{
constexpr uint32_t frames = 512, rate = 48000;
struct Block
{
    uint64_t qpc = 0, qpcEnd = 0;
    uint32_t decodeError = 0;
    int32_t index = 0;
    bool discarded = false, decoded = false;
};
struct Capture
{
    std::vector<Block> blocks;
    std::array<std::vector<int32_t>, 2> raw;
    std::array<std::vector<float>, 2> pcm;
    size_t used = 0;
    uint64_t inputCalls = 0, rendered = 0, submitted = 0, failedSubmissions = 0;
    bool overflow = false, pairingError = false;
    explicit Capture(unsigned seconds)
    {
        const size_t capacity = (size_t(seconds + 3) * rate + frames - 1) / frames + 32;
        blocks.resize(capacity);
        for (size_t ch = 0; ch < 2; ++ch)
        {
            raw[ch].resize(capacity * frames); pcm[ch].resize(capacity * frames);
            // Value initialization touches all sample pages on the cold owner.
            std::fill(raw[ch].begin(), raw[ch].end(), 0);
            std::fill(pcm[ch].begin(), pcm[ch].end(), 0.f);
        }
        if (capacity * (sizeof(Block) + frames * 16) >= 80 * 1024 * 1024)
            throw std::runtime_error("Recording bound exceeds 80MiB");
    }
    static bool input(void* opaque, const float* const samples[2], uint32_t n) noexcept
    {
        auto& c = *static_cast<Capture*>(opaque);
        if (c.overflow || !c.used || n != frames || c.inputCalls + 1 != c.used)
        { c.pairingError = true; return false; }
        const auto offset = (c.used - 1) * frames;
        for (size_t ch = 0; ch < 2; ++ch)
            if (std::memcmp(samples[ch], c.pcm[ch].data() + offset, frames * sizeof(float)) != 0)
            { c.pairingError = true; return false; }
        ++c.inputCalls; return true;
    }
    static bool render(void* opaque, float* const output[2], uint32_t n) noexcept
    {
        if (!output || !output[0] || !output[1] || n != frames) return false;
        std::fill_n(output[0], n, 0.f); std::fill_n(output[1], n, 0.f);
        ++static_cast<Capture*>(opaque)->rendered; return true;
    }
    static void receipt(void* opaque, bool okay, uint32_t) noexcept
    {
        auto& c = *static_cast<Capture*>(opaque);
        if (okay) ++c.submitted; else ++c.failedSubmissions;
    }
};

void writeNew(const std::filesystem::path& path, const void* data, size_t bytes)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create new evidence file");
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{h};
    const auto* p = static_cast<const std::byte*>(data);
    while (bytes)
    {
        const auto count = DWORD((std::min)(bytes, size_t(1024 * 1024)));
        DWORD written = 0;
        if (!WriteFile(h, p, count, &written, nullptr) || written != count)
            throw std::runtime_error("Evidence write incomplete");
        bytes -= count; p += count;
    }
    if (!FlushFileBuffers(h)) throw std::runtime_error("Evidence flush failed");
}
void textNew(const std::filesystem::path& path, const std::string& text)
{ writeNew(path, text.data(), text.size()); }
}

namespace aura::test
{
void observeAsioInput(void* context, const void* const raw[2], const float* const pcm[2],
                      uint32_t n, long index, bool discarded, bool decoded, uint32_t decodeError) noexcept
{
    auto& c = *static_cast<Capture*>(context);
    if (n != frames || c.used >= c.blocks.size()) { c.overflow = true; return; }
    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now)) { c.pairingError = true; return; }
    auto& block = c.blocks[c.used];
    block.qpc = uint64_t(now.QuadPart); block.index = int32_t(index);
    block.discarded = discarded; block.decoded = !discarded && decoded; block.decodeError = decodeError;
    const auto offset = c.used * frames;
    for (size_t ch = 0; ch < 2; ++ch)
    {
        std::memcpy(c.raw[ch].data() + offset, raw[ch], frames * sizeof(int32_t));
        std::memcpy(c.pcm[ch].data() + offset, pcm[ch], frames * sizeof(float));
    }
    if (!QueryPerformanceCounter(&now)) c.pairingError = true;
    block.qpcEnd = uint64_t(now.QuadPart);
    ++c.used;
}
}

int wmain(int argc, wchar_t** argv)
{
    try
    {
        if (argc != 5 || std::wstring(argv[1]) != L"--arm-zero-output-capture") return 2;
        const std::wstring token = argv[4];
        if (token != L"75") return 2; // Fixed finite experiment, not arbitrary recording.
        struct Apartment
        {
            HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
        } apartment;
        if (FAILED(apartment.result)) throw std::runtime_error("STA owner initialization failed");
        const std::filesystem::path directory(argv[3]);
        if (!directory.is_absolute() || !std::filesystem::create_directory(directory)) return 2;
        Capture capture(75);
        aura::AsioOutput::Config config;
        config.driverId = argv[2]; config.sampleRate = rate; config.frames = frames;
        config.captureInput = true; config.discardInitialInput = true;
        config.inputLeftChannel = 4; config.inputRightChannel = 5;
        config.leftChannel = 0; config.rightChannel = 1;
        int32_t driverError = 0;
        uint64_t clipped = 0, conversions = 0, startedTick = 0, stoppedTick = 0;
        bool started = false;
        std::string startupError;
        DWORD waited = WAIT_FAILED;
        LARGE_INTEGER frequency{};
        if (!QueryPerformanceFrequency(&frequency)) throw std::runtime_error("QPC unavailable");
        {
            aura::AsioOutput output;
            std::string error;
            if (!output.open(config, Capture::render, &capture, error, Capture::receipt, Capture::input))
                throw std::runtime_error(error);
            const auto& info = output.info();
            if (info.currentRate != rate || info.inputChannels.size() <= 5 || info.channels.size() < 2
                || info.inputChannels[4].nativeType != 18 || info.inputChannels[5].nativeType != 18
                || info.channels[0].nativeType != 18 || info.channels[1].nativeType != 18)
                throw std::runtime_error("Expected exact native Int32LSB input/output geometry");
            textNew(directory / "opened.json", "{\"rate\":48000,\"frames\":512,\"nativeType\":18,\"input\":[4,5],\"output\":[0,1],\"render\":\"zeros\",\"integerDither\":false}\n");
            started = output.start(startupError);
            if (started)
            {
                startedTick = GetTickCount64();
                try
                {
                    textNew(directory / "ready.json", "{\"pid\":" + std::to_string(GetCurrentProcessId())
                        + ",\"startedTick\":" + std::to_string(startedTick) + "}\n");
                    const auto deadline = startedTick + 75000;
                    const HANDLE fault = output.faultEvent();
                    waited = WAIT_TIMEOUT;
                    for (;;)
                    {
                        const auto now = GetTickCount64();
                        if (now >= deadline) break;
                        const auto remaining = DWORD((std::min)(deadline - now, uint64_t(1000)));
                        const auto result = MsgWaitForMultipleObjects(1, &fault, FALSE, remaining, QS_ALLINPUT);
                        if (result == WAIT_OBJECT_0 + 1)
                        {
                            MSG message{};
                            for (unsigned count = 0; count < 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count)
                            { TranslateMessage(&message); DispatchMessageW(&message); }
                        }
                        else if (result != WAIT_TIMEOUT) { waited = result; break; }
                    }
                }
                catch (const std::exception& e) { startupError = e.what(); waited = WAIT_FAILED; }
            }
            output.stop(); stoppedTick = GetTickCount64();
            driverError = output.errorCode(); clipped = output.clippedSamples();
            conversions = output.conversionFailures();
        } // Driver disposed/released and callback quiesced before evidence I/O.
        if (!startupError.empty()) textNew(directory / "startup-error.txt", startupError);
        std::ostringstream blocks;
        blocks << "block,qpc,qpcEnd,index,discarded,decoded,decodeError\n";
        for (size_t i = 0; i < capture.used; ++i)
        {
            const auto& b = capture.blocks[i];
            blocks << i << ',' << b.qpc << ',' << b.qpcEnd << ',' << b.index << ',' << b.discarded << ',' << b.decoded << ',' << b.decodeError << '\n';
        }
        textNew(directory / "blocks.csv", blocks.str());
        for (size_t ch = 0; ch < 2; ++ch)
        {
            writeNew(directory / (ch ? "native-right.s32" : "native-left.s32"), capture.raw[ch].data(), capture.used * frames * sizeof(int32_t));
            writeNew(directory / (ch ? "decoded-right.f32" : "decoded-left.f32"), capture.pcm[ch].data(), capture.used * frames * sizeof(float));
        }
        uint64_t validFrames = 0, largestGap = 0;
        bool ordered = true;
        for (size_t i = 0; i < capture.used; ++i)
        {
            const auto& b = capture.blocks[i];
            if (!b.discarded && b.decoded) validFrames += frames;
            ordered &= b.qpcEnd >= b.qpc;
            if (i)
            {
                ordered &= b.qpc >= capture.blocks[i-1].qpcEnd;
                if (b.qpc >= capture.blocks[i-1].qpc)
                    largestGap = (std::max)(largestGap, b.qpc - capture.blocks[i-1].qpc);
            }
        }
        const double span = capture.used > 1
            ? double(capture.blocks[capture.used-1].qpc - capture.blocks[0].qpc) / double(frequency.QuadPart) : 0;
        const bool coverage = started && stoppedTick - startedTick >= 75000 && validFrames >= 74u * rate
            && validFrames <= 76u * rate && ordered && span >= 74 && span <= 76
            && double(largestGap) / double(frequency.QuadPart) <= 4.0 * frames / rate;
        const bool okay = started && startupError.empty() && coverage && waited == WAIT_TIMEOUT && !driverError && !clipped && !conversions
            && !capture.overflow && !capture.pairingError && capture.used > 0
            && capture.inputCalls == capture.used && capture.submitted == capture.used
            && capture.rendered == capture.used && !capture.failedSubmissions;
        std::ostringstream report;
        report << "{\"passed\":" << (okay ? "true" : "false")
            << ",\"started\":" << (started ? "true" : "false") << ",\"coverage\":" << (coverage ? "true" : "false")
            << ",\"validFrames\":" << validFrames << ",\"hostBlockSpanSeconds\":" << span
            << ",\"largestHostGapTicks\":" << largestGap << ",\"orderedHostBlocks\":" << (ordered ? "true" : "false")
            << ",\"waitResult\":" << waited << ",\"driverError\":" << driverError
            << ",\"clipped\":" << clipped << ",\"conversionFailures\":" << conversions
            << ",\"overflow\":" << capture.overflow << ",\"pairingError\":" << capture.pairingError
            << ",\"blocks\":" << capture.used << ",\"inputCalls\":" << capture.inputCalls
            << ",\"renderCalls\":" << capture.rendered << ",\"submitted\":" << capture.submitted
            << ",\"failedSubmissions\":" << capture.failedSubmissions
            << ",\"qpcFrequency\":" << frequency.QuadPart << ",\"startedTick\":" << startedTick
            << ",\"stoppedTick\":" << stoppedTick << ",\"sampleFramesPerBlock\":512,\"outputAlwaysZero\":true}\n";
        textNew(directory / "result.json", report.str());
        std::cout << report.str(); return okay ? 0 : 1;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 3; }
}
