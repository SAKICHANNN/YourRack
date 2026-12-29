#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace aura
{
// Thread-confined codec: use separate instances for capture and render threads.
// prepare must run while its callback is stopped. No conversion allocates or locks.
class PcmCodec
{
public:
    enum class Type { signedInteger, float32 };
    enum class Dither { off, tpdf };
    enum class DecodePolicy { stereoOnly, surroundToStereo };
    enum class Error { none, invalidFormat, invalidBuffer, overlappingBuffers, nonFinite, invalidPadding };
    struct Format
    {
        uint32_t sampleRate = 48000;
        uint16_t channels = 2, containerBits = 32, validBits = 32, blockAlign = 8;
        Type type = Type::float32;
        uint32_t channelMask = 0;
    };
    struct Statistics { uint64_t clippedSamples=0, nonFiniteSamples=0, invalidPaddingSamples=0, failedCalls=0; };
    struct DownmixLayout { const char* name; unsigned summedSpeakers; double headroomDb; };
    static const DownmixLayout* downmixLayout(uint32_t channels, uint32_t mask) noexcept;
    // Known speaker layouts use fixed headroom and omit LFE; encode requires stereo.
    bool prepare(Format, Dither = Dither::off, uint64_t seed = 1, size_t maxFrames = 65536,
        DecodePolicy = DecodePolicy::stereoOnly) noexcept;
    // Planar span lengths define frame count; packed span is its byte capacity.
    // Packed data may be unaligned. Planar floats must have natural alignment.
    // Invalid/overlapping buffers are untouched. Invalid sample payloads silence
    // the complete output payload. In either case callers MUST handle false.
    bool decode(std::span<const std::byte> interleaved, std::span<float> left, std::span<float> right) noexcept;
    // Optional activity counts frames with a nonzero code on a channel whose
    // input exceeds the activity floor. Dither alone cannot light the meter.
    bool encode(std::span<const float> left, std::span<const float> right, std::span<std::byte> interleaved,
        uint32_t* programmeFrames = nullptr) noexcept;
    Statistics statistics() const noexcept { return stats; }
    Error lastError() const noexcept { return error; }
    Format format() const noexcept { return layout; }
private:
    static bool overlaps(const void*,size_t,const void*,size_t) noexcept;
    static uint64_t mixSeed(uint64_t&) noexcept;
    double uniform(int channel) noexcept;
    bool buffers(const void* packed,size_t bytes,const void* left,size_t leftFrames,const void* right,size_t rightFrames) noexcept;
    bool fail(Error e) noexcept { error=e;++stats.failedCalls;return false; }
    Format layout {};
    Statistics stats {};
    Error error = Error::invalidFormat;
    Dither mode = Dither::off;
    uint64_t random[2] {};
    double downmix[2][8] {};
    size_t maximum = 0;
    bool prepared = false;
};
}
