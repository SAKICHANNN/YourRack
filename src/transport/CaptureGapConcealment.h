#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace aura::transport
{
// Capture-thread only. Missing samples are always counted as concealed.
// The replacement uses already observed samples or bounded fades.
class CaptureGapConcealment
{
public:
    static constexpr uint32_t rampFrames = 64;
    bool renderGap(float* const channels[2], uint32_t count,
                   uint32_t inputRate = 0, const float* const nextPacket[2] = nullptr,
                   uint32_t nextFrames = 0, bool* usedRepeatedWaveform = nullptr) noexcept
    {
        if (usedRepeatedWaveform) *usedRepeatedWaveform = false;
        if (count)
        {
            // The first intact packet is already available. Compare its
            // actual phase across the missing interval before writing a fill.
            const auto period = count > inputRate / 2000 && count <= inputRate / 50
                && nextPacket && rampIndex == rampFrames ? repeatingPeriod(count, nextPacket, nextFrames) : 0;
            if (period)
            {
                uint32_t phase = 0;
                for (uint32_t n = 0; n < count; ++n)
                {
                    const auto index = historyIndex(period, phase);
                    channels[0][n] = history[0][index];
                    channels[1][n] = history[1][index];
                    if (++phase == period) phase = 0;
                }
                historyFrames = 0;
                if (usedRepeatedWaveform) *usedRepeatedWaveform = true;
                return true;
            }
            historyFrames = 0;
        }
        // A confirmed gap has both boundary samples. Keep its entire
        // transition inside the missing frames. Do not interrupt an existing
        // recovery or apply this to an unknown packet boundary.
        if (count && inputRate && nextPacket && haveTail && rampIndex == rampFrames)
        {
            if (count <= inputRate / 2000)
            {
                for (int c = 0; c < 2; ++c)
                    for (uint32_t i = 0; i < count; ++i)
                        channels[c][i] = std::lerp(last[c], nextPacket[c][0], float(i + 1) / float(count + 1));
                return true;
            }
            if (count < 2 * rampFrames)
            {
                for (int c = 0; c < 2; ++c)
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        const auto t = float(i + 1) / float(count + 1);
                        channels[c][i] = std::lerp(last[c], nextPacket[c][0], t * t * (3.f - 2.f * t));
                    }
                return true;
            }
            const auto fadeInStart = count - rampFrames;
            for (int c = 0; c < 2; ++c)
            {
                std::fill(channels[c] + rampFrames, channels[c] + fadeInStart, 0.f);
                for (uint32_t i = 0; i < rampFrames; ++i)
                {
                    const auto t = float(i + 1) / float(rampFrames + 1);
                    const auto weight = t * t * (3.f - 2.f * t);
                    channels[c][rampFrames - 1 - i] = last[c] * weight;
                    channels[c][fadeInStart + i] = nextPacket[c][0] * weight;
                }
            }
            return true;
        }
        const auto ramp = std::min(count, rampFrames);
        for (int c = 0; c < 2; ++c)
        {
            for (uint32_t i = 0; i < count; ++i)
                channels[c][i] = i < ramp ? last[c] * (1.0f - float(i + 1) / float(ramp)) : 0.0f;
            if (count) last[c] = 0;
        }
        if (count) haveTail = false;
        return false;
    }
    // Known position continuity preserves submitted PCM instead of inventing a
    // new marker fade. This does not certify content: callers still report the
    // discontinuity. Unknown positions retain the conservative default fade.
    // A ramp already started for a real gap/unknown boundary must finish.
    void processPacket(float* const channels[2], uint32_t count, bool recovery,
                       bool continuousWithPrevious = false) noexcept
    {
        if (!count) return;
        if (!continuousWithPrevious) historyFrames = 0;
        if (recovery && !continuousWithPrevious)
        { origin[0] = last[0]; origin[1] = last[1]; rampIndex = 0; }
        const auto faded = std::min(count, rampFrames - rampIndex);
        for (uint32_t i = 0; i < faded; ++i)
        {
            const auto weight = float(++rampIndex) / float(rampFrames);
            for (int c = 0; c < 2; ++c)
                channels[c][i] = origin[c] * (1.0f - weight) + channels[c][i] * weight;
        }
        remember(channels, count, faded);
        for (int c = 0; c < 2; ++c) last[c] = channels[c][count - 1];
        haveTail = true;
    }
private:
    static constexpr uint32_t historyCapacity = 2048;
    uint32_t historyIndex(uint32_t window, uint32_t offset) const noexcept
    { return (writePosition - window + offset) & (historyCapacity - 1); }

    uint32_t repeatingPeriod(uint32_t missing, const float* const next[2], uint32_t nextFrames) const noexcept
    {
        const uint32_t limit = std::min({512u, historyFrames / 3, nextFrames / 2});
        uint32_t comparisons = 0;
        for (uint32_t period = 8; period <= limit; ++period)
        {
            bool matches = true, varied = false;
            for (uint32_t n = 0; n < period && matches; ++n)
            {
                // Cap work even on nearly constant PCM with many false periods.
                if (++comparisons > 8192) return 0;
                const auto current = historyIndex(period, n);
                const auto older = historyIndex(period * 2, n);
                const auto oldest = historyIndex(period * 3, n);
                for (int c = 0; c < 2; ++c)
                {
                    const auto value = history[c][current];
                    matches &= std::abs(value) <= 1 && value == history[c][older] && value == history[c][oldest];
                    varied |= value != history[c][historyIndex(period, 0)];
                }
            }
            if (!matches || !varied) continue;
            auto phase = missing % period;
            for (uint32_t n = 0; n < 2 * period && matches; ++n)
            {
                if (++comparisons > 8192) return 0;
                const auto expected = historyIndex(period, phase);
                matches = next[0][n] == history[0][expected] && next[1][n] == history[1][expected];
                if (++phase == period) phase = 0;
            }
            if (matches) return period;
        }
        return 0;
    }

    void remember(float* const channels[2], uint32_t count, uint32_t faded) noexcept
    {
        if (faded) historyFrames = 0;
        const auto stored = std::min(count - faded, historyCapacity);
        const auto first = std::min(stored, historyCapacity - writePosition);
        for (int c = 0; c < 2; ++c)
        {
            const auto* begin = channels[c] + count - stored;
            std::copy_n(begin, first, history[c].data() + writePosition);
            std::copy_n(begin + first, stored - first, history[c].data());
        }
        writePosition = (writePosition + stored) & (historyCapacity - 1);
        historyFrames = std::min(historyFrames + stored, historyCapacity);
    }

    std::array<std::array<float, historyCapacity>, 2> history{};
    float last[2]{}, origin[2]{};
    uint32_t rampIndex = rampFrames, writePosition = 0, historyFrames = 0;
    bool haveTail = false;
};
}
