#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>

namespace aura
{
// A fixed-pole, feed-forward residual bell. No lookahead, sample delay,
// allocation, clipping or makeup. This is not a peak limiter or a detector
// of musical intent. Static passive magnitude does not bound dynamic peaks.
class DynamicEqKernel
{
public:
    struct Controls
    {
        double thresholdDb = -24, ratio = 4, rangeDb = 0;
        double attackMs = 10, releaseMs = 100;
        bool operator==(const Controls&) const = default;
    };
    static bool validControls(const Controls& c) noexcept
    {
        return std::isfinite(c.thresholdDb) && c.thresholdDb >= -90 && c.thresholdDb <= 0
            && std::isfinite(c.ratio) && c.ratio >= 1 && c.ratio <= 20
            && std::isfinite(c.rangeDb) && c.rangeDb >= 0 && c.rangeDb <= 24
            && std::isfinite(c.attackMs) && c.attackMs >= .1 && c.attackMs <= 100
            && std::isfinite(c.releaseMs) && c.releaseMs >= 10 && c.releaseMs <= 2000;
    }
    // Frequency and Q are construction parameters here, not live controls.
    // The eventual processor must provide explicit, verified shape transitions.
    // Reject unrepresentable centres rather than silently clamping the curve.
    bool prepare(double sampleRate, double centreHz, double q, const Controls& c) noexcept
    {
        if (!std::isfinite(sampleRate) || sampleRate < 8000 || sampleRate > 384000
            || !std::isfinite(centreHz) || centreHz < 20 || centreHz > 20000 || centreHz >= .45 * sampleRate
            || !std::isfinite(q) || q < .3 || q > 8 || !validControls(c)) return false;
        const double g = std::tan(std::numbers::pi_v<double> * centreHz / sampleRate);
        const double damping = 1 / q;
        const double first = 1 / (1 + g * (g + damping));
        rate = sampleRate; k = damping; a1 = first; a2 = g * first; a3 = g * a2;
        detectorPole = std::exp(-1 / (.01 * rate)); // 10 ms POWER averaging, per channel.
        ready = true; setControls(c); reset(); return true;
    }
    bool setControls(const Controls& c) noexcept
    {
        if (!ready || !validControls(c)) return false;
        controls = c;
        attackPole = std::exp(-1000 / (c.attackMs * rate));
        releasePole = std::exp(-1000 / (c.releaseMs * rate));
        return true;
    }
    void reset() noexcept { integrators = {}; powers = {}; cutDb = 0; failed = false; }
    void release() noexcept { ready = false; reset(); }
    bool isPrepared() const noexcept { return ready; }
    bool processingFailed() const noexcept { return failed; }
    double reductionDb() const noexcept { return cutDb; }
    double detectorDb() const noexcept
    { return 10 * std::log10(std::max(1e-30, std::max(powers[0], powers[1]))); }
    Controls currentControls() const noexcept { return controls; }

    // The same-sample normalized TPT bandpass is exposed for independent
    // transfer-function tests. Calling it advances filter history only.
    double bandpass(std::size_t channel, double x) noexcept
    {
        auto& state = integrators[channel];
        const double v3 = x - state[1];
        const double v1 = a1 * state[0] + a2 * v3;
        const double v2 = state[1] + a2 * state[0] + a3 * v3;
        state = {2 * v1 - state[0], 2 * v2 - state[1]};
        return k * v1;
    }

    bool process(float* left, float* right, std::size_t frames) noexcept
    {
        if (!ready || failed || (frames && (!left || !right))) return false;
        for (std::size_t n = 0; n < frames; ++n)
            if (!std::isfinite(left[n]) || !std::isfinite(right[n]))
                return fail(left, right, frames);
        for (std::size_t n = 0; n < frames; ++n)
        {
            const std::array<float, 2> input{left[n], right[n]};
            std::array<double, 2> band{};
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                band[channel] = bandpass(channel, input[channel]);
                powers[channel] = detectorPole * powers[channel]
                    + (1 - detectorPole) * band[channel] * band[channel];
            }
            const double over = std::max(0., detectorDb() - controls.thresholdDb);
            const double wanted = std::min(controls.rangeDb, over * (1 - 1 / controls.ratio));
            const double pole = wanted > cutDb ? attackPole : releasePole;
            cutDb = pole * cutDb + (1 - pole) * wanted;
            // A declared negligible tail floor gives finite-time exact neutral
            // after release. It is not a gate on the input or detector history.
            if (wanted == 0 && cutDb < 1e-9) cutDb = 0;
            if (cutDb == 0) continue; // Preserve original float bits, including -0.
            const double gain = std::exp(-cutDb * (std::numbers::ln10_v<double> / 20));
            std::array<double, 2> output{};
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                output[channel] = input[channel] + (gain - 1) * band[channel];
                if (!std::isfinite(output[channel]) || std::abs(output[channel]) > std::numeric_limits<float>::max())
                    return fail(left, right, frames);
            }
            left[n] = float(output[0]); right[n] = float(output[1]);
        }
        return true;
    }
private:
    bool fail(float* left, float* right, std::size_t frames) noexcept
    {
        if (left) std::fill_n(left, frames, 0.f);
        if (right) std::fill_n(right, frames, 0.f);
        integrators = {}; powers = {}; cutDb = 0; failed = true;
        return false;
    }
    Controls controls;
    std::array<std::array<double, 2>, 2> integrators{};
    std::array<double, 2> powers{};
    double rate = 0, k = 1, a1 = 1, a2 = 0, a3 = 0;
    double detectorPole = 0, attackPole = 0, releasePole = 0, cutDb = 0;
    bool ready = false, failed = false;
};
}
