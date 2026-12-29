#pragma once
#include <windows.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace aura::test
{
// Excluded diagnostic targets only. This is a retained host callback observation,
// not a device-clock trace or proof that hardware presented a submitted buffer.
class AsioRenderedPcmCapture
{
public:
    struct Block
    {
        uint64_t ordinal = 0, frameOffset = 0;
        int64_t copyBeginQpc = 0, copyEndQpc = 0;
        uint32_t frames = 0, inputBytes = 0, outputBytes = 0;
        int32_t inputType = -1, outputType = -1, index = -1;
        bool discarded = false, decodeOkay = false, inputAccepted = false;
        bool renderOkay = false, encodeOkay = false, geometryOkay = false;
        bool rawCopied = false, decodedCopied = false, renderedCopied = false, encodedCopied = false;
        bool finished = false, submitted = false;
        bool acquiredInputValid() const noexcept { return !discarded && decodeOkay && rawCopied && decodedCopied; }
    };

    // Cold allocation/touch only. Supported native representations are 18
    // (Int32LSB) and 19 (Float32LSB), both exactly four bytes per channel sample.
    // Storage includes three seconds plus 32 blocks of startup/drain headroom.
    // A failed preparation remains exportable as diagnostic-unavailable.
    AsioRenderedPcmCapture(uint32_t rate, uint32_t frames, uint32_t seconds,
                           int32_t expectedInputType, int32_t expectedOutputType) noexcept;
    ~AsioRenderedPcmCapture();
    AsioRenderedPcmCapture(const AsioRenderedPcmCapture&) = delete;
    AsioRenderedPcmCapture& operator=(const AsioRenderedPcmCapture&) = delete;

    // One process-local binding, independent of AsioOutput's opaque DSP Context.
    // Bind before backend.start; stop/join the backend before unbind/destruction.
    // Unbind is NOT a callback quiescence operation and must never race a hook.
    bool bind() noexcept;
    void unbind() noexcept;
    bool available() const noexcept { return preparationError == ERROR_SUCCESS; }
    const char* issue() const noexcept { return problem ? problem : ""; }
    DWORD error() const noexcept { return preparationError; }
    uint64_t observedBlocks() const noexcept { return beforeCount; }
    uint64_t finishedBlocks() const noexcept { return finishCount; }
    uint64_t submittedBlocks() const noexcept { return submittedCount; }
    uint64_t failedSubmissions() const noexcept { return failedSubmissionCount; }
    bool overflowed() const noexcept { return overflow; }
    bool pairingFailed() const noexcept { return pairingError || pending; }
    bool geometryFailed() const noexcept { return geometryError; }
    bool pointersFailed() const noexcept { return pointerError; }
    bool timingFailed() const noexcept { return timingUnavailable; }
    size_t capacityBlocks() const noexcept { return records.size(); }
    uint64_t qpcFrequency() const noexcept { return frequency; }
    // The only live cross-thread recorder view. Records/sample spans remain
    // post-join only; the first immutable callback geometry publishes once.
    bool nativeGeometryObserved() const noexcept { return initialGeometry.load(std::memory_order_acquire)!=0; }
    bool nativeGeometryMatches() const noexcept { return initialGeometry.load(std::memory_order_acquire)==1; }

    // Inspect only after backend stop/join and unbind. Missing sample families
    // remain zero initialized and their Block::*Copied flags remain false.
    std::span<const Block> blocks() const noexcept { return {records.data(), used}; }
    std::span<const std::byte> rawInput(size_t channel) const noexcept;
    std::span<const float> decodedInput(size_t channel) const noexcept;
    std::span<const float> renderedOutput(size_t channel) const noexcept;
    std::span<const std::byte> encodedOutput(size_t channel) const noexcept;

    // Existing absolute owned directory, after backend join/unbind. Every file
    // uses CREATE_NEW. Partial exports are retained; an existing file is never
    // replaced. The summary reserves the namespace before any PCM is written.
    DWORD exportFiles(const std::filesystem::path& directory) noexcept;

private:
    friend void observeAsioRenderedPcm(const void* const[2], const float* const[2],
        const float* const[2], const void* const[2], uint32_t, uint32_t, uint32_t,
        int32_t, int32_t, long, bool, bool, bool, bool, bool) noexcept;
    friend void finishAsioRenderedPcm(bool) noexcept;
    void observe(const void* const[2], const float* const[2], const float* const[2],
        const void* const[2], uint32_t, uint32_t, uint32_t, int32_t, int32_t, long,
        bool, bool, bool, bool, bool) noexcept;
    void finish(bool) noexcept;
    void failPreparation(DWORD, const char*) noexcept;

    std::vector<Block> records;
    std::array<std::vector<std::byte>, 2> raw, encoded;
    std::array<std::vector<float>, 2> decoded, rendered;
    uint32_t selectedRate = 0, blockFrames = 0, requestedSeconds = 0;
    int32_t selectedInputType = -1, selectedOutputType = -1;
    uint64_t frequency = 0, beforeCount = 0, finishCount = 0;
    uint64_t submittedCount = 0, failedSubmissionCount = 0;
    size_t used = 0, pendingSlot = size_t(-1);
    DWORD preparationError = ERROR_SUCCESS;
    const char* problem = nullptr;
    bool bound = false, everBound = false, exportAttempted = false;
    bool pending = false, overflow = false, pairingError = false;
    bool geometryError = false, pointerError = false, timingUnavailable = false;
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    std::atomic<uint32_t> initialGeometry{0};
};

// The first hook copies BEFORE outputReady can hand encoded storage back to the
// provider. The finish hook records the final result AFTER fault silence. A
// failed submission does not claim that the earlier encoded image was played.
void observeAsioRenderedPcm(const void* const raw[2], const float* const decoded[2],
    const float* const rendered[2], const void* const encoded[2], uint32_t frames,
    uint32_t inputBytes, uint32_t outputBytes, int32_t inputType, int32_t outputType,
    long index, bool discarded, bool decodeOkay, bool inputAccepted,
    bool renderOkay, bool encodeOkay) noexcept;
void finishAsioRenderedPcm(bool submitted) noexcept;
}
