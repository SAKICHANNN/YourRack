#pragma once
#include <algorithm>
#include <cstdint>

namespace aura::transport
{
// The render owner fades the programme. If the input or worker fails during
// the fade, it holds the last gain for the existing emergency ramp.
class OutputStopFade
{
public:
    void prepare(uint32_t rate) noexcept
    {
        total = (rate + 99) / 100;
        position = 0;
        gain = 1.0f;
        started = false;
    }
    void begin() noexcept { started = true; }
    bool begun() const noexcept { return started; }
    bool complete() const noexcept { return started && position == total; }
    uint32_t remainingFrames() const noexcept { return total - position; }

    void applyStereo(float* left, float* right, uint32_t count, bool emergency) noexcept
    {
        if (emergency)
        {
            for (uint32_t n = 0; n < count; ++n)
            {
                left[n] *= gain;
                right[n] *= gain;
            }
            return;
        }

        const auto faded = std::min(count, remainingFrames());
        for (uint32_t n = 0; n < faded; ++n, ++position)
        {
            const auto remaining = float(total - 1 - position) / float(total - 1);
            gain = remaining * remaining * (3.0f - 2.0f * remaining);
            left[n] *= gain;
            right[n] *= gain;
        }
        std::fill_n(left + faded, count - faded, 0.0f);
        std::fill_n(right + faded, count - faded, 0.0f);
    }

private:
    uint32_t total = 0, position = 0;
    float gain = 1.0f;
    bool started = false;
};
}
