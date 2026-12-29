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
        bool dualStageDetector = false;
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
        smoothDetectorPole = std::exp(-1 / (.005 * rate));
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
    void reset() noexcept { integrators = {}; powers = {}; smoothFirst = {}; smoothPowers = {}; cutDb = 0; failed = false; }
    void release() noexcept { ready = false; reset(); }
    bool isPrepared() const noexcept { return ready; }
    bool processingFailed() const noexcept { return failed; }
    double reductionDb() const noexcept { return cutDb; }
    double detectorDb() const noexcept
    {
        const auto& selected = controls.dualStageDetector ? smoothPowers : powers;
        return 10 * std::log10(std::max(1e-30, std::max(selected[0], selected[1])));
    }
    Controls currentControls() const noexcept { return controls; }

    // Output sample bound for any input history in [-1, 1], at a fixed shape.
    // The dynamic coefficient may take any value up to the full 24 dB cut.
    // This calculation belongs to the editor, outside the audio callback.
    static double samplePeakGainBound(double sampleRate, double centreHz, double q) noexcept
    {
        DynamicEqKernel kernel;
        if (!kernel.prepare(sampleRate, centreHz, q, {})) return std::numeric_limits<double>::quiet_NaN();
        struct Matrix { double a, b, c, d; };
        const Matrix step{2 * kernel.a1 - 1, -2 * kernel.a2, 2 * kernel.a2, 1 - 2 * kernel.a3};
        auto power = step;
        const auto maxRow = [](Matrix m) { return std::max(std::abs(m.a) + std::abs(m.b), std::abs(m.c) + std::abs(m.d)); };
        std::size_t length = 1;
        while (maxRow(power) > 1. / 64 && length < (1u << 20))
        {
            power = {power.a * power.a + power.b * power.c, power.b * (power.a + power.d),
                power.c * (power.a + power.d), power.d * power.d + power.b * power.c};
            length *= 2;
        }
        const double contraction = maxRow(power);
        if (!std::isfinite(contraction) || contraction >= 1) return std::numeric_limits<double>::quiet_NaN();

        // Bandpass impulse tail h[n+1] = C A^n B. Sum one exact prefix,
        // then bound each remaining block using ||A^length|| and the
        // decayed state at the end of the prefix.
        const double b0 = kernel.k * kernel.a2;
        const double c0 = kernel.k * kernel.a1, c1 = -b0;
        double state0 = 2 * kernel.a2, state1 = 2 * kernel.a3;
        double row0 = c0, row1 = c1, prefix = 0, rowSum = 0;
        for (std::size_t n = 0; n < length; ++n)
        {
            prefix += std::abs(c0 * state0 + c1 * state1);
            rowSum += std::abs(row0) + std::abs(row1);
            const double nextState = step.a * state0 + step.b * state1;
            state1 = step.c * state0 + step.d * state1;
            state0 = nextState;
            const double nextRow = row0 * step.a + row1 * step.c;
            row1 = row0 * step.b + row1 * step.d;
            row0 = nextRow;
        }
        const double tail = rowSum * std::max(std::abs(state0), std::abs(state1)) / (1 - contraction);
        const double maximumCut = 1 - std::pow(10., -.05 * 24);
        // The direct coefficient 1 - cut*b0 stays nonnegative. Credit its
        // cancellation before bounding the older input samples.
        return 1 + maximumCut * std::max(0., prefix + tail - b0);
    }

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
        const double compression = 1 - 1 / controls.ratio;
        const bool canCut = compression != 0 && controls.rangeDb != 0;
        for (std::size_t n = 0; n < frames; ++n)
        {
            const std::array<float, 2> input{left[n], right[n]};
            std::array<double, 2> band{};
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                band[channel] = bandpass(channel, input[channel]);
                powers[channel] = detectorPole * powers[channel]
                    + (1 - detectorPole) * band[channel] * band[channel];
                // Both observations stay warm, even at exact-neutral range.
                // Keep the original recurrence/order intact for legacy PCM.
                smoothFirst[channel] = smoothDetectorPole * smoothFirst[channel]
                    + (1 - smoothDetectorPole) * band[channel] * band[channel];
                smoothPowers[channel] = smoothDetectorPole * smoothPowers[channel]
                    + (1 - smoothDetectorPole) * smoothFirst[channel];
            }
            const double wanted = canCut
                ? std::min(controls.rangeDb, std::max(0., detectorDb() - controls.thresholdDb) * compression)
                : 0.;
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
        integrators = {}; powers = {}; smoothFirst = {}; smoothPowers = {}; cutDb = 0; failed = true;
        return false;
    }
    Controls controls;
    std::array<std::array<double, 2>, 2> integrators{};
    std::array<double, 2> powers{};
    std::array<double, 2> smoothFirst{}, smoothPowers{};
    double rate = 0, k = 1, a1 = 1, a2 = 0, a3 = 0;
    double detectorPole = 0, attackPole = 0, releasePole = 0, cutDb = 0;
    double smoothDetectorPole = 0;
    bool ready = false, failed = false;
};
}
