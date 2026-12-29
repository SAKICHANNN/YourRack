#pragma once
#include <atomic>
#include <cmath>

namespace aura
{
// Display ballistics only, never a PCM transform or an interval-exact maximum.
// One quiesced-owner/audio writer; any number of non-consuming GUI readers.
class AudioPeakEnvelope
{
public:
    static_assert(std::atomic<float>::is_always_lock_free);
    static float releaseFactor(int frames, double sampleRate) noexcept
    {
        return frames > 0 && std::isfinite(sampleRate) && sampleRate > 0
            ? float(std::pow(10., -1.2 * double(frames) / sampleRate)) : 0.f;
    }
    void update(float peak, float release) noexcept
    {
        if (!std::isfinite(peak) || peak < 0) { reset(); return; }
        const float falling = held * release;
        held = peak > falling ? peak : falling;
        if (held < 1.e-12f) held = 0;
        published.store(held, std::memory_order_relaxed);
    }
    void reset() noexcept { held = 0; published.store(0, std::memory_order_relaxed); }
    float load() const noexcept { return published.load(std::memory_order_relaxed); }
private:
    float held = 0;
    std::atomic<float> published{0};
};
}
