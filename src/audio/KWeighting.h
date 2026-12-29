#pragma once
#include <array>
#include <cmath>
#include <cstddef>

namespace aura {
// Fixed-state stereo K-weighting only; no windows, PCM writes or audio delay.
// ITU-R BS.1770-5 Annex 1. Same rate-adjusted design as LoudnessMeter.h,
// from libebur128's ebur128_init_filter (MIT; licenses/LIBEBUR128-COPYING).
// Kept local to comparison to avoid changing the live meter's publication path.
class KWeightingStereo {
public:
    // Stopped owner supplies the graph's validated base sample rate.
    void prepare(double rate) noexcept {
        constexpr double pi = 3.141592653589793238462643383279502884;
        const double k = std::tan(pi * 1681.974450955533 / rate);
        constexpr double q = .7071752369554196;
        const double vh = std::pow(10., 3.999843853973347 / 20.);
        const double vb = std::pow(vh, .4996667741545416);
        const double norm = 1. + k / q + k * k;
        shelf = {(vh + vb * k / q + k * k) / norm,
                 2. * (k * k - vh) / norm,
                 (vh - vb * k / q + k * k) / norm,
                 2. * (k * k - 1.) / norm, (1. - k / q + k * k) / norm};
        const double rlbK = std::tan(pi * 38.13547087602444 / rate);
        const double rlbNorm = 1. + rlbK / .5003270373238773 + rlbK * rlbK;
        // RLB numerator is deliberately not divided by rlbNorm.
        rlb = {1., -2., 1., 2. * (rlbK * rlbK - 1.) / rlbNorm,
               (1. - rlbK / .5003270373238773 + rlbK * rlbK) / rlbNorm};
        reset();
    }
    void reset() noexcept { states = {}; }
    double process(int channel, double sample) noexcept {
        return states[std::size_t(channel)][1].process(rlb, states[std::size_t(channel)][0].process(shelf, sample));
    }
private:
    struct Coefficients { double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };
    struct Biquad {
        double z1 = 0, z2 = 0;
        double process(const Coefficients& c, double x) noexcept {
            const double y = c.b0 * x + z1;
            z1 = c.b1 * x - c.a1 * y + z2;
            z2 = c.b2 * x - c.a2 * y;
            if (std::abs(z1) < 1e-100) z1 = 0;
            if (std::abs(z2) < 1e-100) z2 = 0;
            return y;
        }
    };
    Coefficients shelf{}, rlb{};
    std::array<std::array<Biquad, 2>, 2> states{};
};
}
