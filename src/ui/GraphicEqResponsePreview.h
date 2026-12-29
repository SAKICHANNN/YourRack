#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>

namespace aura
{
// UI-owned snapshot. Build only while the owner's immutable prepared FIR can
// be read; no audio histories, preparation or mutable parameter access here.
class GraphicEqResponsePreview
{
public:
    static constexpr std::size_t points = 257;
    GraphicEqResponsePreview(std::span<const float> impulse, std::uint32_t rate, std::size_t firGroupDelay = 0)
    {
        available = rate != 0 && !impulse.empty();
        if (available)
        {
            double absoluteSum = 0;
            for (const auto tap : impulse) absoluteSum += std::abs(double(tap));
            // The triangle inequality bounds every dry/wet mixture, including
            // either FIR phase mode, without reading any processing history.
            if (std::isfinite(absoluteSum)) peakBound = std::max(1.0, absoluteSum);
        }
        for (std::size_t i = 0; i < points; ++i)
        {
            valid[i] = available && frequency(i) <= double(rate) / 2;
            if (!valid[i]) continue;
            const double angle = -2 * std::numbers::pi * frequency(i) / double(rate);
            const std::complex<double> step{std::cos(angle), std::sin(angle)};
            std::complex<double> rotation{1, 0}, sum{};
            for (const auto tap : impulse) { sum += double(tap) * rotation; rotation *= step; }
            // Runtime dry is delayed by the linear FIR group delay as well as
            // convolution buffering. Remove their common phase before MIX.
            responses[i] = sum * std::polar(1.0, -angle * double(firGroupDelay));
            valid[i] = std::isfinite(sum.real()) && std::isfinite(sum.imag());
        }
    }
    static double frequency(std::size_t index) noexcept { return 20 * std::pow(1000., double(index) / (points - 1)); }
    bool isAvailable() const noexcept { return available; }
    // Static sample-domain bound for |input| <= 1, not a true-peak limit.
    // Conservative across all MIX values; post-MIX TRIM is excluded.
    double transientTrimDb() const noexcept { return -1.0 - 20 * std::log10(peakBound); }
    double db(std::size_t index, double mixPercent, double trimDb) const noexcept
    {
        if (index >= points || !valid[index]) return std::numeric_limits<double>::quiet_NaN();
        const double wet = mixPercent / 100;
        // The dry path and FIR output share the same computational delay.
        // Preserve their relative phase before taking magnitude.
        const double magnitude = std::abs((1 - wet) + wet * responses[index]);
        return magnitude > 0 ? 20 * std::log10(magnitude) + trimDb : -300.;
    }
private:
    std::array<std::complex<double>, points> responses{};
    std::array<bool, points> valid{};
    bool available = false;
    double peakBound = std::numeric_limits<double>::quiet_NaN();
};
}
