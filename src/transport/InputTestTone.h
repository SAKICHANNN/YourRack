#pragma once

#include "PcmCodec.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>

namespace aura::transport
{
inline constexpr uint32_t inputTestToneHz = 997;
inline constexpr float inputTestTonePeakCap = 0.003f;

// Measure one exact frequency on decoded input, outside the signal path.
// A matched window establishes frequency content, never the source of a signal.
class InputTestToneDetector
{
public:
    struct Match
    {
        uint64_t frames = 0;
        std::array<uint64_t, 2> isolatedEnd{};
    };

    void prepare(uint32_t rate) noexcept
    {
        window = rate > 2 * inputTestToneHz ? rate / 4 : 0;
        coefficient = window ? 2 * std::cos(2 * std::numbers::pi * inputTestToneHz / rate) : 0;
        observed = 0;
        reset();
    }

    void reset() noexcept { elapsed = 0; channels = {}; }
    uint64_t observedFrames() const noexcept { return observed; }

    Match measure(const float* const input[2], uint32_t count, double energy, bool hasSignal, bool limitInputLevel = true) noexcept
    {
        // Normal programme above the test range and silent packets need no
        // recurrence. Also discard partial windows across those boundaries.
        const double limit = 2.0 * count * inputTestTonePeakCap * inputTestTonePeakCap;
        const auto first = observed;
        observed += count;
        if (!window || !hasSignal || !std::isfinite(energy) || (limitInputLevel && energy > limit)) { reset(); return {}; }
        Match matched;
        for (uint32_t i = 0; i < count; ++i)
        {
            for (std::size_t channel = 0; channel < channels.size(); ++channel)
            {
                auto& state = channels[channel];
                const double sample = input[channel][i];
                const double next = sample + coefficient * state.recent - state.previous;
                state.energy += sample * sample;
                state.previous = state.recent;
                state.recent = next;
            }
            if (++elapsed == window)
            {
                unsigned mask = 0;
                for (size_t channel = 0; channel < channels.size(); ++channel)
                {
                    const auto& state = channels[channel];
                    // Squared Goertzel magnitude at the exact frequency.
                    const double magnitude = state.recent * state.recent + state.previous * state.previous
                        - coefficient * state.recent * state.previous;
                    if (state.energy >= 1.0e-14 * window && 2 * magnitude >= 0.75 * window * state.energy)
                        mask |= 1u << channel;
                }
                if (mask) matched.frames += window;
                // Record a side only when the opposite side is at least 20 dB quieter.
                for (size_t channel = 0; channel < channels.size(); ++channel)
                    if (mask == (1u << channel) && channels[1 - channel].energy <= 0.01 * channels[channel].energy)
                        matched.isolatedEnd[channel] = first + i + 1;
                reset();
            }
        }
        return matched;
    }

private:
    struct Channel { double recent = 0, previous = 0, energy = 0; };
    std::array<Channel, 2> channels{};
    uint64_t observed = 0;
    uint32_t window = 0, elapsed = 0;
    double coefficient = 0;
};

// Inspect the device's encoded stereo samples only after a capture match.
// The caller publishes matching frames and channel positions only after ReleaseBuffer succeeds.
class RenderTestToneDetector
{
public:
    void prepare(PcmCodec::Format format) noexcept
    {
        blockAlign = codec.prepare(format, PcmCodec::Dither::off, 1, chunk) ? format.blockAlign : 0;
        observationFrames = format.sampleRate * 4;
        remaining = 0;
        lastCaptureMatch = 0;
        submitted = 0;
        detector.prepare(format.sampleRate);
    }

    InputTestToneDetector::Match stage(std::span<const std::byte> encoded, uint32_t count, uint64_t captureMatchedFrames) noexcept
    {
        const auto first = submitted;
        submitted += count;
        if (!blockAlign) return {};
        if (captureMatchedFrames != lastCaptureMatch)
        {
            if (!remaining) detector.reset();
            lastCaptureMatch = captureMatchedFrames;
            remaining = observationFrames;
        }
        const auto observedFrames = std::min(count, remaining);
        remaining -= observedFrames;
        if (!observedFrames) return {};
        if (encoded.size() < size_t(observedFrames) * blockAlign) { detector.reset(); return {}; }
        InputTestToneDetector::Match matched;
        for (uint32_t offset = 0; offset < observedFrames;)
        {
            const auto length = std::min(chunk, observedFrames - offset);
            if (!codec.decode(encoded.subspan(size_t(offset) * blockAlign, size_t(length) * blockAlign),
                    {left.data(), length}, {right.data(), length}))
            { detector.reset(); return {}; }
            double energy = 0;
            for (uint32_t i = 0; i < length; ++i)
                energy += double(left[i]) * left[i] + double(right[i]) * right[i];
            const float* channels[]{left.data(), right.data()};
            const auto observedBefore = detector.observedFrames();
            const auto part = detector.measure(channels, length, energy, energy > 0, false);
            matched.frames += part.frames;
            for (size_t channel = 0; channel < part.isolatedEnd.size(); ++channel)
                if (const auto end = part.isolatedEnd[channel])
                    matched.isolatedEnd[channel] = first + offset + (end - observedBefore);
            offset += length;
        }
        return matched;
    }

private:
    static constexpr uint32_t chunk = 256;
    std::array<float, chunk> left{}, right{};
    PcmCodec codec;
    InputTestToneDetector detector;
    uint64_t lastCaptureMatch = 0, submitted = 0;
    uint32_t remaining = 0, observationFrames = 0, blockAlign = 0;
};
}
