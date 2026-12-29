#pragma once
#include <cstddef>
#include <cstdint>

namespace aura
{
// Thread confined. Prepare and read statistics only while the callback is stopped.
// No ASIO SDK, platform, allocation, or synchronization dependency.
class AsioSampleCodec
{
public:
    struct Format
    {
        uint32_t containerBits = 0, validBits = 0;
        bool floating = false, bigEndian = false, rightJustified = false;
    };
    struct Statistics { uint64_t clippedSamples = 0, nonFiniteSamples = 0, failedCalls = 0; };
    enum class Error { none, invalidFormat, invalidBuffer, overlappingBuffers, nonFinite, outOfRange, invalidSample };

    // Partial integer formats are exactly ASIO's sign-extended, right-justified
    // 16/18/20/24 bits in 32 bits. Left-aligned partial WASAPI formats reject.
    // Floating point accepts full-width IEEE binary32/binary64, without TPDF.
    bool prepare(Format, bool tpdf = false, uint32_t maxFrames = 65536) noexcept;

    // Both native planes must be writable for min(frames,maxFrames)*bytes/sample;
    // raw pointers cannot prove capacity. Input planes contain frames aligned
    // floats. Native planes may be unaligned. Input L/R may share read-only data.
    // A failure after successful prepare silences every nonnull native plane's
    // bounded payload (even when input is null, overlapping, or nonfinite).
    // For oversized calls only maxFrames are silenced; caller must latch a fault.
    // Missing/unprepared output memory cannot be silenced. Never submit on false.
    // Optional count of frames with both material source signal and a nonzero
    // native sample on the same channel. Dither on silence does not count.
    bool encode(const float* const input[2], void* const native[2], uint32_t frames,
        uint32_t* programmeFrames = nullptr) noexcept;
    // Read-only native input -> float graph boundary, same prepared layouts.
    // Accepts unaligned native planes. Float outputs must be aligned, disjoint
    // from each other and both native payloads; native planes may share data.
    // No clipping/dither. Validate the complete block before conversion. NaN/Inf,
    // float64 outside float range and malformed partial-integer sign extension
    // reject, with disjoint valid outputs cleared. Pointer/alias/capacity errors
    // leave memory untouched so a malformed output cannot overwrite input.
    // Raw pointers cannot prove actual allocation sizes. Never consume on false.
    bool decode(const void* const native[2], float* const output[2], uint32_t frames) noexcept;
    Statistics statistics() const noexcept { return stats; }
    Error lastError() const noexcept { return error; }
    Format format() const noexcept { return layout; }

private:
    static bool addressRange(const void*, size_t) noexcept;
    static bool overlaps(const void*, size_t, const void*, size_t) noexcept;
    double uniform(unsigned channel) noexcept;
    bool fail(Error e) noexcept { error = e; ++stats.failedCalls; return false; }
    Format layout {};
    Statistics stats {};
    Error error = Error::invalidFormat;
    uint64_t random[2] {};
    uint32_t maximum = 0;
    bool prepared = false, dither = false;
};
}
