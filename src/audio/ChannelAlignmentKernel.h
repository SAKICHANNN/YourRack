#pragma once
#include "SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <type_traits>
#include <vector>

namespace aura
{
struct ChannelAlignmentSettings
{
    float leftGainDb = 0, rightGainDb = 0, leftDelayMs = 0, rightDelayMs = 0;
    bool leftInvert = false, rightInvert = false;
    bool operator==(const ChannelAlignmentSettings &) const = default;
};

// Portable stereo calibration. Delay is a causal integer tap, not an SRC or
// fractional interpolation. Stable unity taps preserve input float bits.
// Live tap crossfades can create transitional comb filtering; they are not
// all-pass delay modulation. Lifecycle/state operations belong to a stopped
// owner; setSettings/process belong to the processing thread.
template<bool FixedTaps, template<class> class Allocator = std::allocator>
class BasicChannelAlignmentKernel
{
  public:
    static constexpr std::size_t stateSize = 32;
    // 20 ms at the maximum internal rate, plus the current input. Keep every
    // accepted tap distinct from the write position, including 7680 at 384 kHz.
    static constexpr std::size_t delayCapacity = internalProcessingSampleRates.back() / 50u + 1u;
    static bool validRate(double rate) noexcept
    {
        return supportedInternalProcessingSampleRate(rate);
    }
    static bool validSettings(const ChannelAlignmentSettings &s) noexcept
    {
        return validGain(s.leftGainDb) && validGain(s.rightGainDb)
            && validDelay(s.leftDelayMs) && validDelay(s.rightDelayMs);
    }
    static ChannelAlignmentSettings canonical(const ChannelAlignmentSettings &s) noexcept
    {
        return {snap(s.leftGainDb, 100), snap(s.rightGainDb, 100),
                snap(s.leftDelayMs, 1000), snap(s.rightDelayMs, 1000), s.leftInvert, s.rightInvert};
    }
    static int delaySamples(float ms, double rate) noexcept
    {
        return validDelay(ms) && validRate(rate) ? int(std::round(double(ms) * rate / 1000.)) : -1;
    }
    // CHN1: magic[4], four IEEE binary32 LE controls[16], left/right bool[2],
    // ten zero reserved bytes. Invalid decode preserves the destination.
    static bool encodeState(const ChannelAlignmentSettings &s,
                            std::array<std::uint8_t, stateSize> &bytes) noexcept
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!validSettings(s)) return false;
        const auto v = canonical(s);
        bytes = {}; writeLE(bytes.data(), 0x314e4843u);
        const std::array<float, 4> fields{v.leftGainDb, v.rightGainDb, v.leftDelayMs, v.rightDelayMs};
        for (std::size_t n = 0; n < fields.size(); ++n)
            writeLE(bytes.data() + 4 + 4 * n, std::bit_cast<std::uint32_t>(fields[n]));
        bytes[20] = std::uint8_t(v.leftInvert); bytes[21] = std::uint8_t(v.rightInvert);
        return true;
    }
    static bool decodeState(const void *data, std::size_t size, ChannelAlignmentSettings &output) noexcept
    {
        if (!data || size != stateSize) return false;
        const auto *b = static_cast<const std::uint8_t *>(data);
        if (readLE(b) != 0x314e4843u || b[20] > 1 || b[21] > 1) return false;
        for (std::size_t n = 22; n < stateSize; ++n) if (b[n] != 0) return false;
        const ChannelAlignmentSettings candidate{readFloat(b + 4), readFloat(b + 8),
            readFloat(b + 12), readFloat(b + 16), b[20] != 0, b[21] != 0};
        if (!validSettings(candidate)) return false;
        output = canonical(candidate); return true;
    }
    bool prepare(const ChannelAlignmentSettings &s, double sampleRate) noexcept
    {
        release();
        if (!validRate(sampleRate) || !validSettings(s)) return false;
        requested = canonical(s);
        if constexpr (FixedTaps)
        {
            const auto tap = std::max(delaySamples(requested.leftDelayMs, sampleRate),
                                      delaySamples(requested.rightDelayMs, sampleRate));
            if (tap > 0)
            {
                try { history.resize(2 * (std::size_t(tap) + 1)); }
                catch (...) { release(); return false; }
            }
        }
        rate = sampleRate; rampLength = std::max(1, int(std::round(rate * .02)));
        prepared = true; reset(); return true;
    }
    bool setSettings(const ChannelAlignmentSettings &s) noexcept requires (!FixedTaps)
    {
        if (!prepared || !validSettings(s)) return false;
        const auto candidate = canonical(s);
        const auto gains = signedGains(candidate);
        const std::array<float, 2> delays{candidate.leftDelayMs, candidate.rightDelayMs};
        for (std::size_t n = 0; n < channels.size(); ++n)
        {
            auto &ch = channels[n];
            if (gains[n] != ch.gainTarget)
            {
                ch.gainTarget = gains[n]; ch.gainRemaining = rampLength;
                ch.gainStep = (ch.gainTarget - ch.gain) / rampLength;
            }
            ch.queuedTap = delaySamples(delays[n], rate);
        }
        requested = candidate; return true;
    }
    void process(float *left, float *right, std::size_t frames) noexcept
    {
        if (!left || !right) return;
        if (!prepared)
        { std::fill_n(left, frames, 0.f); std::fill_n(right, frames, 0.f); return; }
        const auto capacity = historyCapacity();
        auto* const leftHistory = history.data();
        auto* const rightHistory = capacity > 1 ? leftHistory + capacity : nullptr;
        for (std::size_t n = 0; n < frames; ++n)
        {
            // Read both channels before either output write, including aliased buffers.
            const std::array<float, 2> dry{left[n], right[n]};
            const float a = tick(channels[0], dry[0], leftHistory, capacity);
            const float b = tick(channels[1], dry[1], rightHistory, capacity);
            left[n] = a; right[n] = b;
            if (++position == capacity) position = 0;
        }
    }
    void reset() noexcept
    {
        channels = {}; position = 0;
        if (!prepared) return;
        const auto gains = signedGains(requested);
        const std::array<float, 2> delays{requested.leftDelayMs, requested.rightDelayMs};
        for (std::size_t n = 0; n < channels.size(); ++n)
        {
            channels[n].gain = channels[n].gainTarget = gains[n];
            channels[n].tap = channels[n].queuedTap = delaySamples(delays[n], rate);
        }
    }
    void release() noexcept
    {
        if constexpr (FixedTaps) decltype(history){}.swap(history);
        prepared = false; rate = 0; requested = {}; rampLength = 1; reset();
    }
    bool isPrepared() const noexcept { return prepared; }

  private:
    std::size_t historyCapacity() const noexcept
    {
        if constexpr (FixedTaps) return history.empty() ? 1 : history.size() / 2;
        else return delayCapacity;
    }
    static bool validGain(float value) noexcept { return std::isfinite(value) && value >= -24 && value <= 6; }
    static bool validDelay(float value) noexcept { return std::isfinite(value) && value >= 0 && value <= 20; }
    static float snap(float value, double scale) noexcept { return float(std::round(double(value) * scale) / scale); }
    static bool finiteFloat(float value) noexcept
    { return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u; }
    static std::array<double, 2> signedGains(const ChannelAlignmentSettings &s) noexcept
    {
        return {std::pow(10., double(s.leftGainDb) / 20.) * (s.leftInvert ? -1 : 1),
                std::pow(10., double(s.rightGainDb) / 20.) * (s.rightInvert ? -1 : 1)};
    }
    static std::uint32_t readLE(const std::uint8_t *b) noexcept
    {
        std::uint32_t result = 0;
        for (int n = 0; n < 4; ++n) result |= std::uint32_t(b[n]) << (8 * n);
        return result;
    }
    static float readFloat(const std::uint8_t *b) noexcept { return std::bit_cast<float>(readLE(b)); }
    static void writeLE(std::uint8_t *b, std::uint32_t value) noexcept
    { for (int n = 0; n < 4; ++n) b[n] = std::uint8_t(value >> (8 * n)); }
    struct Channel
    {
        std::size_t validHistory = 0;
        double gain = 1, gainTarget = 1, gainStep = 0;
        int gainRemaining = 0, tap = 0, nextTap = 0, queuedTap = 0, fadeRemaining = 0;
    };
    float tick(Channel &ch, float dry, float* delayLine, std::size_t capacity) noexcept
    {
        // A fault invalidates old taps without rewriting the entire audio
        // delay line. Only subsequent writes become visible to either tap.
        if (!finiteFloat(dry)) { ch.validHistory = 0; dry = 0; }
        if (capacity > 1) delayLine[position] = dry;
        ch.validHistory = std::min(capacity, ch.validHistory + 1);
        if constexpr (!FixedTaps)
        {
            if (ch.gainRemaining > 0)
            {
                ch.gain += ch.gainStep;
                if (--ch.gainRemaining == 0) ch.gain = ch.gainTarget;
            }
            if (ch.fadeRemaining == 0 && ch.queuedTap != ch.tap)
            { ch.nextTap = ch.queuedTap; ch.fadeRemaining = rampLength; }
        }
        const auto read = [&](int tap) noexcept
        {
            const auto delay = std::size_t(tap);
            if (delay == 0) return dry;
            if (delay >= ch.validHistory) return 0.f;
            const auto index = position + capacity - delay;
            return delayLine[index >= capacity ? index - capacity : index];
        };
        float delayed = read(ch.tap);
        if constexpr (!FixedTaps)
        {
            if (ch.fadeRemaining > 0)
            {
                const float next = read(ch.nextTap);
                const double fraction = double(rampLength - ch.fadeRemaining + 1) / rampLength;
                delayed = ch.fadeRemaining == 1 ? next
                    : float((1 - fraction) * double(delayed) + fraction * double(next));
                if (--ch.fadeRemaining == 0) ch.tap = ch.nextTap;
            }
        }
        // No arithmetic at stable +/- unity: preserve subnormal and signed-zero
        // bits even when the adapter has enabled flush-to-zero/denormals-are-zero.
        if (ch.gain == 1) return delayed;
        if (ch.gain == -1) return std::bit_cast<float>(std::bit_cast<std::uint32_t>(delayed) ^ 0x80000000u);
        const double y = double(delayed) * ch.gain;
        if (!std::isfinite(y) || std::abs(y) > double(std::numeric_limits<float>::max()))
        { ch.validHistory = 0; return 0; } // Fault recovery, no limiter.
        return float(y);
    }
    // Fixed native profiles allocate only the current negotiated taps.
    // Live desktop controls keep inline capacity for all future tap edits.
    std::conditional_t<FixedTaps, std::vector<float, Allocator<float>>, std::array<float, 2 * delayCapacity>> history{};
    std::array<Channel, 2> channels{};
    ChannelAlignmentSettings requested;
    double rate = 0;
    std::size_t position = 0;
    int rampLength = 1;
    bool prepared = false;
};
using ChannelAlignmentKernel = BasicChannelAlignmentKernel<false>;
template<template<class> class Allocator>
using FixedChannelAlignmentKernel = BasicChannelAlignmentKernel<true, Allocator>;
} // namespace aura
