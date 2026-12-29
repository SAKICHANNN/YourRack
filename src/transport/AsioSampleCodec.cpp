#include "AsioSampleCodec.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace aura
{
namespace
{
static_assert(sizeof(float) == 4 && sizeof(double) == 8);
static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559);

void writeWord(std::byte* destination, uint32_t bytes, uint64_t bits, bool bigEndian) noexcept
{
    for (uint32_t i = 0; i < bytes; ++i)
        destination[bigEndian ? bytes - 1 - i : i] = std::byte((bits >> (8 * i)) & 255u);
}
uint64_t readWord(const std::byte* source, uint32_t bytes, bool bigEndian) noexcept
{
    uint64_t word = 0;
    for (uint32_t i = 0; i < bytes; ++i)
        word |= uint64_t(std::to_integer<unsigned>(source[bigEndian ? bytes - 1 - i : i])) << (8 * i);
    return word;
}
}

bool AsioSampleCodec::prepare(Format f, bool tpdf, uint32_t maxFrames) noexcept
{
    prepared = false; stats = {}; error = Error::invalidFormat;
    if (!maxFrames || maxFrames > 1048576) return false;
    if (f.floating)
    {
        if ((f.containerBits != 32 && f.containerBits != 64)
            || f.validBits != f.containerBits || tpdf) return false;
    }
    else
    {
        const bool full = f.validBits == f.containerBits
            && (f.containerBits == 16 || f.containerBits == 24 || f.containerBits == 32);
        const bool partial = f.containerBits == 32 && f.rightJustified
            && (f.validBits == 16 || f.validBits == 18 || f.validBits == 20 || f.validBits == 24);
        if (!full && !partial) return false;
    }
    layout = f; maximum = maxFrames; dither = tpdf;
    // Independent nonzero streams; prepare resets deterministic callback replay.
    random[0] = 0x9e3779b97f4a7c15ULL; random[1] = 0xd1b54a32d192ed03ULL;
    prepared = true; error = Error::none; return true;
}

bool AsioSampleCodec::addressRange(const void* p, size_t bytes) noexcept
{
    return !bytes || (p && bytes <= std::numeric_limits<uintptr_t>::max() - reinterpret_cast<uintptr_t>(p));
}

bool AsioSampleCodec::overlaps(const void* a, size_t an, const void* b, size_t bn) noexcept
{
    if (!an || !bn) return false;
    const auto aa = reinterpret_cast<uintptr_t>(a), bb = reinterpret_cast<uintptr_t>(b);
    return aa < bb + bn && bb < aa + an;
}

double AsioSampleCodec::uniform(unsigned channel) noexcept
{
    auto x = random[channel]; x ^= x >> 12; x ^= x << 25; x ^= x >> 27; random[channel] = x;
    return static_cast<double>((x * 2685821657736338717ULL) >> 11) * (1.0 / 9007199254740992.0);
}

bool AsioSampleCodec::decode(const void* const native[2], float* const output[2], uint32_t frames) noexcept
{
    if (!prepared) return fail(Error::invalidFormat);
    if (frames > maximum || !native || !output) return fail(Error::invalidBuffer);
    const void* source[2]{native[0], native[1]};
    float* destination[2]{output[0], output[1]};
    const uint32_t width = layout.containerBits / 8;
    const size_t nativeBytes = size_t(frames) * width, floatBytes = size_t(frames) * sizeof(float);
    if (!addressRange(source[0],nativeBytes) || !addressRange(source[1],nativeBytes)
        || !addressRange(destination[0],floatBytes) || !addressRange(destination[1],floatBytes)
        || reinterpret_cast<uintptr_t>(destination[0]) % alignof(float)
        || reinterpret_cast<uintptr_t>(destination[1]) % alignof(float)) return fail(Error::invalidBuffer);
    if (overlaps(destination[0],floatBytes,destination[1],floatBytes)
        || overlaps(destination[0],floatBytes,source[0],nativeBytes)
        || overlaps(destination[0],floatBytes,source[1],nativeBytes)
        || overlaps(destination[1],floatBytes,source[0],nativeBytes)
        || overlaps(destination[1],floatBytes,source[1],nativeBytes)) return fail(Error::overlappingBuffers);
    if (!frames) { error = Error::none; return true; }
    const auto silence = [&]() noexcept { for (auto* p : destination) std::fill_n(p,frames,0.f); };
    const uint64_t mask = layout.floating ? 0 : ((uint64_t(1) << layout.validBits) - 1);
    const uint64_t sign = layout.floating ? 0 : (uint64_t(1) << (layout.validBits - 1));
    const auto signedCode = [&](uint64_t word) noexcept -> int64_t
    { const auto low = word & mask; return low & sign ? int64_t(low) - int64_t(mask + 1) : int64_t(low); };
    uint64_t nonfinite = 0; bool range = false, invalid = false;
    // The second pass cannot partially adopt a corrupt last-channel/last-frame
    // sample. Neither pass writes driver-owned source memory, including faults.
    for (uint32_t n = 0; n < frames; ++n) for (unsigned ch = 0; ch < 2; ++ch)
    {
        const auto word = readWord(static_cast<const std::byte*>(source[ch]) + size_t(n)*width,width,layout.bigEndian);
        if (layout.floating)
        {
            const double value = width == 4 ? double(std::bit_cast<float>(uint32_t(word))) : std::bit_cast<double>(word);
            if (!std::isfinite(value)) ++nonfinite;
            else if (std::abs(value) > double(std::numeric_limits<float>::max())) range = true;
        }
        else if (layout.validBits != layout.containerBits)
            invalid |= uint32_t(word) != uint32_t(signedCode(word));
    }
    if (nonfinite) { stats.nonFiniteSamples += nonfinite; silence(); return fail(Error::nonFinite); }
    if (range) { silence(); return fail(Error::outOfRange); }
    if (invalid) { silence(); return fail(Error::invalidSample); }
    const double scale = layout.floating ? 1 : std::ldexp(1.0,1-int(layout.validBits));
    for (uint32_t n = 0; n < frames; ++n) for (unsigned ch = 0; ch < 2; ++ch)
    {
        const auto word = readWord(static_cast<const std::byte*>(source[ch]) + size_t(n)*width,width,layout.bigEndian);
        destination[ch][n] = layout.floating
            ? (width == 4 ? std::bit_cast<float>(uint32_t(word)) : float(std::bit_cast<double>(word)))
            : float(double(signedCode(word)) * scale);
    }
    error = Error::none; return true;
}

bool AsioSampleCodec::encode(const float* const input[2], void* const native[2], uint32_t frames,
    uint32_t* programmeFrames) noexcept
{
    if (programmeFrames) *programmeFrames = 0;
    if (!prepared) return fail(Error::invalidFormat);
    const uint32_t width = layout.containerBits / 8;
    const size_t payload = size_t(std::min(frames, maximum)) * width;
    // Snapshot pointer arrays before output writes: malformed aliasing may put
    // either array itself inside a native plane.
    void* destination[2] { native ? native[0] : nullptr, native ? native[1] : nullptr };
    const float* source[2] { input ? input[0] : nullptr, input ? input[1] : nullptr };
    const auto silence = [&]() noexcept
    {
        for (auto* p : destination) if (payload && addressRange(p, payload)) std::memset(p, 0, payload);
    };
    if (frames > maximum || !native || !input
        || !addressRange(destination[0], payload) || !addressRange(destination[1], payload))
    { silence(); return fail(Error::invalidBuffer); }
    if (!frames) { error = Error::none; return true; }
    const size_t inputBytes = size_t(frames) * sizeof(float);
    if (!addressRange(source[0], inputBytes) || !addressRange(source[1], inputBytes)
        || reinterpret_cast<uintptr_t>(source[0]) % alignof(float)
        || reinterpret_cast<uintptr_t>(source[1]) % alignof(float))
    { silence(); return fail(Error::invalidBuffer); }
    if (overlaps(destination[0], payload, destination[1], payload)
        || overlaps(destination[0], payload, source[0], inputBytes)
        || overlaps(destination[0], payload, source[1], inputBytes)
        || overlaps(destination[1], payload, source[0], inputBytes)
        || overlaps(destination[1], payload, source[1], inputBytes))
    { silence(); return fail(Error::overlappingBuffers); }

    uint64_t nonfinite = 0;
    for (uint32_t n = 0; n < frames; ++n)
        for (const auto* p : source) if (!std::isfinite(p[n])) ++nonfinite;
    if (nonfinite)
    { stats.nonFiniteSamples += nonfinite; silence(); return fail(Error::nonFinite); }

    const int64_t scale = layout.floating ? 0 : int64_t(1) << (layout.validBits - 1);
    uint32_t activity = 0;
    for (uint32_t n = 0; n < frames; ++n)
    {
        bool active = false;
        for (unsigned channel = 0; channel < 2; ++channel)
        {
            const float sample = source[channel][n];
            uint64_t bits;
            if (layout.floating)
            {
                // Float32 is bit preserving (including -0 and subnormals). Every
                // finite input float has an exact binary64 representation.
                bits = width == 4 ? uint64_t(std::bit_cast<uint32_t>(sample))
                                  : std::bit_cast<uint64_t>(static_cast<double>(sample));
            }
            else
            {
                const double value = sample;
                bool clipped = value < -1 || value >= 1;
                int64_t code;
                if (value <= -1) code = -scale;
                else if (value >= 1) code = scale - 1;
                else
                {
                    // Difference of independent U[0,1) draws is genuine +/-1 LSB
                    // triangular dither. Round-nearest ties away from zero.
                    double noise = 0;
                    if (dither) { const double first = uniform(channel); noise = first - uniform(channel); }
                    code = static_cast<int64_t>(std::round(value * static_cast<double>(scale) + noise));
                    if (code < -scale) { code = -scale; clipped = true; }
                    if (code > scale - 1) { code = scale - 1; clipped = true; }
                }
                if (clipped) ++stats.clippedSamples;
                // SDK 2.3 specification pp33-34: partial 32-bit ASIO formats occupy
                // least-significant validBits; upper bits MUST be sign extended.
                // Converting a negative code to unsigned preserves those high ones.
                bits = static_cast<uint64_t>(code);
            }
            writeWord(static_cast<std::byte*>(destination[channel]) + size_t(n) * width, width, bits, layout.bigEndian);
            if (programmeFrames && bits && std::abs(sample) > 1e-7f) active = true;
        }
        activity += active;
    }
    if (programmeFrames) *programmeFrames = activity;
    error = Error::none; return true;
}
}
