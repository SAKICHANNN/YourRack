#pragma once
#include "audio/SampleRates.h"
#include <algorithm>
#include <cstdint>

namespace aura::transport
{
// One output-thread owner, reset only after that owner has stopped. Starts at
// the first nonzero accepted DSP sample, so priming and plugin PDC zeros cannot
// consume the fade. No buffering, latency, allocation or permanent gain change.
class OutputStartupFade
{
public:
    bool prepare(uint32_t rate) noexcept
    {
        total = position = 0; heldGain = 0; started = false;
        if (!supportedAudioSampleRate(rate)) return false;
        total = (rate + 99) / 100; return true;
    }
    void apply(float& left, float& right, bool acceptedDsp) noexcept
    {
        if (total && position == total) return; // Bit-exact steady-state path.
        if (!started && total && acceptedDsp && (left != 0 || right != 0)) started = true;
        if (!started) { left = right = 0; return; }
        // Abort/drain samples use the last emitted gain. The existing stop
        // ramp therefore cannot jump upward during an unfinished startup fade.
        if (acceptedDsp && position < total)
        { heldGain = float(position) / float(total - 1); ++position; }
        left *= heldGain; right *= heldGain;
    }
    void copyStereo(const float* left, const float* right, float* outLeft, float* outRight,
        uint32_t count, bool acceptedDsp) noexcept
    {
        uint32_t offset = 0;
        while (offset < count && (!total || position != total))
        {
            float l = left[offset], r = right[offset];
            apply(l, r, acceptedDsp);
            outLeft[offset] = l; outRight[offset] = r;
            ++offset;
        }
        std::copy_n(left + offset, count - offset, outLeft + offset);
        std::copy_n(right + offset, count - offset, outRight + offset);
    }
    uint32_t durationFrames() const noexcept { return total; }
    uint32_t progressedFrames() const noexcept { return position; }
    float gain() const noexcept { return heldGain; }
private:
    uint32_t total = 0, position = 0;
    float heldGain = 0;
    bool started = false;
};
}
