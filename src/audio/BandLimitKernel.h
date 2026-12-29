#pragma once

#include "SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>

namespace aura
{
struct BandLimitSettings
{
    bool lowCutEnabled = false, highCutEnabled = false;
    float lowCutHz = 20, highCutHz = 20000;
    int lowCutSlope = 12, highCutSlope = 12;
    bool operator==(const BandLimitSettings&) const = default;
};

// Independent Butterworth HP/LP, order 2/4/8, implemented as double SOS.
// Effective Fc is min(target,0.45*Fs). There is no buffering/PDC delay, but
// these IIR filters do change phase and group delay. No peak/quality guarantee.
// One audio owner sets targets and processes. Prepare/reset/release and state
// operations require quiescence. Live edits crossfade two fixed-coefficient
// banks for 20 ms; a fade finishes before the latest queued target is adopted.
// New banks start with empty histories. Edit transients are not transparent.
// All storage is fixed; no allocation, locks or pole interpolation on processing.
class BandLimitKernel
{
public:
    static constexpr std::size_t stateSize = 24;
    static bool validSettings(const BandLimitSettings& s) noexcept
    {
        const auto frequency = [](float hz)
        { return std::isfinite(hz) && hz >= 20 && hz <= 20000 && std::floor(hz) == hz; };
        const auto slope = [](int value) { return value == 12 || value == 24 || value == 48; };
        return frequency(s.lowCutHz) && frequency(s.highCutHz) && slope(s.lowCutSlope) && slope(s.highCutSlope);
    }
    static double effectiveFrequency(float hz, double rate) noexcept
    {
        if (!std::isfinite(hz) || hz < 20 || hz > 20000 || !supportedInternalProcessingSampleRate(rate))
            return std::numeric_limits<double>::quiet_NaN();
        return std::min(double(hz), .45 * rate);
    }
    // Static target response, not a measurement of a transitioning filter.
    // Valid stop-band endpoints return -inf. Invalid arguments return NaN.
    static double responseDb(const BandLimitSettings& s, double rate, double hz) noexcept
    {
        if (!validSettings(s) || !supportedInternalProcessingSampleRate(rate)
            || !std::isfinite(hz) || hz < 0 || hz > .5 * rate)
            return std::numeric_limits<double>::quiet_NaN();
        if ((hz == 0 && s.lowCutEnabled) || (hz == .5 * rate && s.highCutEnabled))
            return -std::numeric_limits<double>::infinity();
        if (hz == 0 || hz == .5 * rate) return 0;
        Bank bank; initialise(bank, s, rate);
        const auto z = std::polar(1., -2 * std::numbers::pi_v<double> * hz / rate);
        double result = 0;
        for (std::size_t i = 0; i < bank.count; ++i)
        {
            const auto& c = bank.sections[i];
            const auto h = (c.b0 + c.b1 * z + c.b2 * z * z) / (1. + c.a1 * z + c.a2 * z * z);
            result += 20 * std::log10(std::abs(h));
        }
        return result;
    }
    // BLM1: LE magic, flags (bit0 HP/bit1 LP), binary32 HP/LP Hz, uint32
    // HP/LP slopes. No histories. Invalid encode/decode leaves output intact.
    static bool encodeState(const BandLimitSettings& s, std::array<std::uint8_t, stateSize>& bytes) noexcept
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!validSettings(s)) return false;
        std::array<std::uint8_t, stateSize> next{};
        writeLE(next.data(), 0x314d4c42u);
        writeLE(next.data() + 4, (s.lowCutEnabled ? 1u : 0u) | (s.highCutEnabled ? 2u : 0u));
        writeLE(next.data() + 8, std::bit_cast<std::uint32_t>(s.lowCutHz));
        writeLE(next.data() + 12, std::bit_cast<std::uint32_t>(s.highCutHz));
        writeLE(next.data() + 16, std::uint32_t(s.lowCutSlope));
        writeLE(next.data() + 20, std::uint32_t(s.highCutSlope));
        bytes = next; return true;
    }
    static bool decodeState(const void* data, std::size_t size, BandLimitSettings& output) noexcept
    {
        if (!data || size != stateSize) return false;
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        if (readLE(bytes) != 0x314d4c42u || (readLE(bytes + 4) & ~3u) != 0) return false;
        const auto low = readLE(bytes + 16), high = readLE(bytes + 20);
        if ((low != 12 && low != 24 && low != 48) || (high != 12 && high != 24 && high != 48)) return false;
        const auto flags = readLE(bytes + 4);
        const BandLimitSettings next{(flags & 1u) != 0, (flags & 2u) != 0,
            std::bit_cast<float>(readLE(bytes + 8)), std::bit_cast<float>(readLE(bytes + 12)), int(low), int(high)};
        if (!validSettings(next)) return false;
        output = next; return true;
    }
    bool prepare(const BandLimitSettings& s, double sampleRate) noexcept
    {
        release();
        if (!validSettings(s) || !supportedInternalProcessingSampleRate(sampleRate)) return false;
        rate = sampleRate; fadeFrames = std::uint32_t(sampleRate) / 50u;
        requested = s; prepared = true; reset(); return true;
    }
    bool setSettings(const BandLimitSettings& s) noexcept
    {
        if (!prepared || !validSettings(s)) return false;
        requested = s; return true;
    }
    void release() noexcept
    {
        prepared = false; rate = 0; requested = {}; banks = {}; active = 0;
        fading = false; fadeFrames = 1; fadePosition = 0;
    }
    void reset() noexcept
    {
        if (prepared) { initialise(banks[0], requested, rate); initialise(banks[1], requested, rate); }
        else banks = {};
        active = 0; fading = false; fadePosition = 0;
    }
    bool isPrepared() const noexcept { return prepared; }
    void process(float* left, float* right, std::size_t frames) noexcept
    {
        if (frames == 0) return;
        if (!prepared) { std::fill_n(left, frames, 0.f); std::fill_n(right, frames, 0.f); return; }
        if (!fading && !sameTransfer(requested, banks[active].settings)) beginFade();
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const double weight = fading ? double(fadePosition + 1) / fadeFrames : 0;
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                auto& sample = (channel == 0 ? left : right)[frame];
                if (!std::isfinite(sample)) { clearChannel(channel); sample = 0; continue; }
                // No float arithmetic/conversion in unity, including signed
                // zero and subnormals under a host's FTZ/DAZ environment.
                if (banks[active].count == 0 && (!fading || banks[1 - active].count == 0)) continue;
                const double first = tick(banks[active], channel, sample);
                const double second = fading ? tick(banks[1 - active], channel, sample) : first;
                const double limit = double(std::numeric_limits<float>::max());
                const double output = fading ? (1 - weight) * first + weight * second : first;
                if (!std::isfinite(first) || !std::isfinite(second) || !std::isfinite(output)
                    || std::abs(first) > limit || std::abs(second) > limit || std::abs(output) > limit)
                { clearChannel(channel); sample = 0; }
                else sample = static_cast<float>(output);
            }
            if (fading && ++fadePosition == fadeFrames)
            {
                active = 1 - active; fading = false;
                if (!sameTransfer(requested, banks[active].settings)) beginFade();
            }
        }
    }

private:
    bool sameTransfer(const BandLimitSettings& a, const BandLimitSettings& b) const noexcept
    {
        // Stored controls may change while bypassed, or two target frequencies
        // may map to the same effective cutoff. Preserve the warm bank in both
        // cases; a new cold bank would audibly disturb an unchanged transfer.
        return a.lowCutEnabled == b.lowCutEnabled && a.highCutEnabled == b.highCutEnabled
            && (!a.lowCutEnabled || (a.lowCutSlope == b.lowCutSlope
                && effectiveFrequency(a.lowCutHz, rate) == effectiveFrequency(b.lowCutHz, rate)))
            && (!a.highCutEnabled || (a.highCutSlope == b.highCutSlope
                && effectiveFrequency(a.highCutHz, rate) == effectiveFrequency(b.highCutHz, rate)));
    }
    struct Coefficients { double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };
    struct History { double z1 = 0, z2 = 0; };
    struct Bank
    {
        BandLimitSettings settings;
        std::array<Coefficients, 8> sections{};
        std::array<std::array<History, 8>, 2> history{};
        std::size_t count = 0;
    };
    static void initialise(Bank& bank, const BandLimitSettings& s, double sampleRate) noexcept
    {
        bank = {}; bank.settings = s;
        const auto append = [&](bool highPass, float target, int slope)
        {
            const int order = slope / 6;
            const double w = 2 * std::numbers::pi_v<double> * effectiveFrequency(target, sampleRate) / sampleRate;
            const double cosine = std::cos(w), sine = std::sin(w);
            const double half = highPass ? std::cos(w * .5) : std::sin(w * .5);
            for (int k = 0; k < order / 2; ++k)
            {
                // Butterworth conjugate poles: distinct Qs, low-Q section
                // first. Repeating Q=1/sqrt(2) would give a different filter.
                const double q = 1 / (2 * std::cos((2 * k + 1) * std::numbers::pi_v<double> / (2 * order)));
                const double alpha = sine / (2 * q), inverseA0 = 1 / (1 + alpha);
                const double b0 = half * half * inverseA0;
                bank.sections[bank.count++] = {b0, (highPass ? -2 : 2) * b0, b0,
                    -2 * cosine * inverseA0, (1 - alpha) * inverseA0};
            }
        };
        // W3C Audio EQ Cookbook HPF/LPF BLT biquads, factored into
        // Butterworth SOS rather than a high-order direct polynomial.
        // https://www.w3.org/TR/audio-eq-cookbook/
        if (s.lowCutEnabled) append(true, s.lowCutHz, s.lowCutSlope);
        if (s.highCutEnabled) append(false, s.highCutHz, s.highCutSlope);
    }
    void beginFade() noexcept
    { initialise(banks[1 - active], requested, rate); fadePosition = 0; fading = true; }
    void clearChannel(std::size_t channel) noexcept
    { banks[0].history[channel] = {}; banks[1].history[channel] = {}; }
    static double tick(Bank& bank, std::size_t channel, double input) noexcept
    {
        for (std::size_t i = 0; i < bank.count; ++i)
        {
            const auto& c = bank.sections[i]; auto& h = bank.history[channel][i];
            const double output = c.b0 * input + h.z1;
            h.z1 = c.b1 * input - c.a1 * output + h.z2;
            h.z2 = c.b2 * input - c.a2 * output;
            if (!std::isfinite(output) || !std::isfinite(h.z1) || !std::isfinite(h.z2))
                return std::numeric_limits<double>::quiet_NaN();
            input = output;
        }
        return input;
    }
    static void writeLE(std::uint8_t* bytes, std::uint32_t word) noexcept
    { for (unsigned i = 0; i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(word >> (8 * i)); }
    static std::uint32_t readLE(const std::uint8_t* bytes) noexcept
    {
        return std::uint32_t{bytes[0]} | (std::uint32_t{bytes[1]} << 8)
            | (std::uint32_t{bytes[2]} << 16) | (std::uint32_t{bytes[3]} << 24);
    }
    std::array<Bank, 2> banks{};
    BandLimitSettings requested;
    double rate = 0;
    std::uint32_t fadeFrames = 1, fadePosition = 0;
    std::size_t active = 0;
    bool prepared = false, fading = false;
};
} // namespace aura
