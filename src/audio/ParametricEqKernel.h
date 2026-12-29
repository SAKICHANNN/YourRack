#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>

namespace aura
{
enum class EqBandType { lowShelf, bell, highShelf };

struct EqBand
{
    EqBandType type = EqBandType::bell;
    float frequencyHz = 1000, gainDb = 0, q = 1;
    bool operator==(const EqBand &) const = default;
};

struct EqSettings
{
    std::array<EqBand, 5> bands{{{EqBandType::lowShelf, 80, 0, 1},
        {EqBandType::bell, 300, 0, 1}, {EqBandType::bell, 1000, 0, 1},
        {EqBandType::bell, 3000, 0, 1}, {EqBandType::highShelf, 8000, 0, 1}}};
    float preampDb = 0;
    bool operator==(const EqSettings &) const = default;
};

struct EqCoefficients { double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };

// Fixed five-band RBJ kernel for a stopped owner's configuration. No allocation,
// parameter smoothing, clipping or host API. Channel histories are independent.
// prepare/reset/release must not race tick.
template<std::size_t Channels>
class BasicParametricEqKernel
{
  public:
    static constexpr std::size_t stateSize = 4 + 14 * 4;
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;
    static bool validRate(double rate) noexcept
    { return std::isfinite(rate) && rate >= minimumSampleRate && rate <= maximumSampleRate; }

    static bool validSettings(const EqSettings &v) noexcept
    {
        if (!std::isfinite(v.preampDb) || v.preampDb < -24 || v.preampDb > 0) return false;
        for (std::size_t n = 0; n < v.bands.size(); ++n)
        {
            const auto &b = v.bands[n];
            const auto type = n == 0 ? EqBandType::lowShelf : n == 4 ? EqBandType::highShelf : EqBandType::bell;
            if (b.type != type || !std::isfinite(b.frequencyHz) || b.frequencyHz < 20 || b.frequencyHz > 20000
                || !std::isfinite(b.gainDb) || b.gainDb < -12 || b.gainDb > 12
                || !std::isfinite(b.q) || b.q < .3f || b.q > 8) return false;
        }
        return true;
    }

    // Caller supplies a valid band and finite rate in [8000,384000]. Shelves
    // always use S=1; their stored Q is validated but does not change the slope.
    static EqCoefficients coefficients(const EqBand &b, double sr) noexcept
    {
        if (b.gainDb == 0) return {}; // Exact identity without cancellation error.
        // RBJ equations, W3C Audio EQ Cookbook (2021-06-08):
        // https://www.w3.org/TR/audio-eq-cookbook/
        const double w = (2 * std::numbers::pi_v<double>) * std::min(double(b.frequencyHz), .45 * sr) / sr;
        const double c = std::cos(w), s = std::sin(w), A = std::pow(10., double(b.gainDb) / 40.);
        double b0, b1, b2, a0, a1, a2;
        if (b.type == EqBandType::bell)
        {
            const double alpha = s / (2. * b.q);
            b0 = 1 + alpha * A; b1 = -2 * c; b2 = 1 - alpha * A;
            a0 = 1 + alpha / A; a1 = -2 * c; a2 = 1 - alpha / A;
        }
        else
        {
            const double t = s * std::sqrt(2 * A), p = A + 1, m = A - 1;
            if (b.type == EqBandType::lowShelf)
            {
                b0 = A * (p - m * c + t); b1 = 2 * A * (m - p * c); b2 = A * (p - m * c - t);
                a0 = p + m * c + t; a1 = -2 * (m + p * c); a2 = p + m * c - t;
            }
            else
            {
                b0 = A * (p + m * c + t); b1 = -2 * A * (m + p * c); b2 = A * (p + m * c - t);
                a0 = p - m * c + t; a1 = 2 * (m - p * c); a2 = p - m * c - t;
            }
        }
        return {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    }

    // EQP1 is exactly 60 bytes: magic then preamp, five Hz/gain pairs and
    // three bell Q values, all IEEE binary32 little endian. Reject atomically.
    static bool decodeState(const void *data, std::size_t size, EqSettings &output) noexcept
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!data || size != stateSize) return false;
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        if (readLE(bytes) != 0x31505145u) return false;
        std::array<float, 14> values{};
        for (std::size_t n = 0; n < values.size(); ++n)
            values[n] = std::bit_cast<float>(readLE(bytes + 4 + 4 * n));
        EqSettings candidate;
        candidate.preampDb = values[0];
        for (std::size_t n = 0; n < candidate.bands.size(); ++n)
        {
            candidate.bands[n].frequencyHz = values[1 + n * 2];
            candidate.bands[n].gainDb = values[2 + n * 2];
            if (n > 0 && n < 4) candidate.bands[n].q = values[10 + n];
        }
        if (!validSettings(candidate)) return false;
        output = candidate;
        return true;
    }

    bool prepare(const EqSettings &v, double sampleRate) noexcept
    {
        release();
        // Preserve the processor's finite interval, without rounding rates.
        if (!validRate(sampleRate) || !validSettings(v)) return false;
        gain = std::pow(10., double(v.preampDb) / 20.);
        neutral = v.preampDb == 0;
        for (std::size_t n = 0; n < sections.size(); ++n)
        {
            sections[n] = coefficients(v.bands[n], sampleRate);
            neutral = neutral && v.bands[n].gainDb == 0;
        }
        prepared = true;
        return true;
    }

    double tick(std::size_t channel, double input) noexcept
    {
        if (!prepared || channel >= history.size()) return 0;
        if (!std::isfinite(input))
        {
            history[channel] = {};
            input = 0;
        }
        double x = input * gain;
        for (std::size_t n = 0; n < sections.size(); ++n)
        {
            const auto &c = sections[n];
            auto &h = history[channel][n];
            const double y = c.b0 * x + h.z1;
            h.z1 = c.b1 * x - c.a1 * y + h.z2;
            h.z2 = c.b2 * x - c.a2 * y;
            x = y;
        }
        if (!std::isfinite(x) || std::abs(x) > double(std::numeric_limits<float>::max()))
        {
            history[channel] = {};
            return 0; // Boundary fault recovery, not normal gain limiting.
        }
        return x;
    }

    void reset() noexcept { history = {}; }
    void release() noexcept
    {
        prepared = false;
        neutral = true;
        gain = 1;
        sections = {};
        reset();
    }
    bool isNeutral() const noexcept { return neutral; }
    bool isPrepared() const noexcept { return prepared; }
    bool hasHistoryAbove(double limit) const noexcept
    {
        constexpr auto magnitude = UINT64_C(0x7fffffffffffffff);
        const auto bound = std::bit_cast<std::uint64_t>(limit);
        for (const auto& channel : history)
            for (const auto& section : channel)
                if ((std::bit_cast<std::uint64_t>(section.z1) & magnitude) > bound
                    || (std::bit_cast<std::uint64_t>(section.z2) & magnitude) > bound)
                    return true;
        return false;
    }

  private:
    static std::uint32_t readLE(const std::uint8_t *p) noexcept
    {
        std::uint32_t v = 0;
        for (int n = 0; n < 4; ++n) v |= std::uint32_t(p[n]) << (8 * n);
        return v;
    }
    struct History { double z1 = 0, z2 = 0; };
    std::array<EqCoefficients, 5> sections{};
    std::array<std::array<History, 5>, Channels> history{};
    double gain = 1;
    bool neutral = true, prepared = false;
};
using ParametricEqKernel = BasicParametricEqKernel<2>;
} // namespace aura
