#pragma once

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
struct CrossfeedSettings
{
    float feed = 0, cutoffHz = 700, delayMs = .35f, trimDb = 0;
    bool operator==(const CrossfeedSettings &) const = default;
};

// Independent first-order crossfeed: each output retains a same-sample direct
// path and receives a low-passed, fractionally delayed opposite channel.
// No host/OS dependencies, allocations, locks, limiter or added direct latency.
// prepare/reset/release are stopped-owner operations; setSettings and tick are
// owned by the processing thread. A live delay ramp can modulate pitch.
class CrossfeedKernel
{
  public:
    static constexpr std::size_t stateSize = 20;
    static constexpr std::size_t delayCapacity = 386; // 384 samples + interpolation guard.
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;

    static bool validSettings(const CrossfeedSettings &s) noexcept
    {
        return std::isfinite(s.feed) && s.feed >= 0 && s.feed <= 40
            && std::isfinite(s.cutoffHz) && s.cutoffHz >= 200 && s.cutoffHz <= 2000
            && std::isfinite(s.delayMs) && s.delayMs >= 0 && s.delayMs <= 1
            && std::isfinite(s.trimDb) && s.trimDb >= -12 && s.trimDb <= 0;
    }
    static bool validRate(double rate) noexcept
    {
        return std::isfinite(rate) && rate >= minimumSampleRate && rate <= maximumSampleRate;
    }
    static double pole(double cutoffHz, double rate) noexcept
    {
        const double t = std::tan(std::numbers::pi_v<double> * cutoffHz / rate);
        return (1 - t) / (1 + t);
    }
    static double directMagnitude(const CrossfeedSettings &s) noexcept
    {
        if (!validSettings(s)) return std::numeric_limits<double>::quiet_NaN();
        return std::pow(10., double(s.trimDb) / 20.) * (1 - double(s.feed) / 100.);
    }
    // Static target response, including linear-interpolation delay droop; this
    // is not a measured spectrum or the response of a transitioning system.
    static std::complex<double> crossResponse(const CrossfeedSettings &s, double rate, double hz) noexcept
    {
        if (!validSettings(s) || !validRate(rate) || !std::isfinite(hz) || hz < 0 || hz > rate * .5)
            return {std::numeric_limits<double>::quiet_NaN(), 0};
        if (s.feed == 0) return {};
        const double w = 2 * std::numbers::pi_v<double> * hz / rate;
        const auto z = std::polar(1., -w);
        const double p = pole(s.cutoffHz, rate), b = (1 - p) * .5;
        const double d = double(s.delayMs) * rate / 1000., whole = std::floor(d), fraction = d - whole;
        const auto delay = std::polar(1., -w * whole) * ((1 - fraction) + fraction * z);
        return std::pow(10., double(s.trimDb) / 20.) * double(s.feed) / 100.
            * b * (1. + z) / (1. - p * z) * delay;
    }
    static double crossMagnitude(const CrossfeedSettings &s, double rate, double hz) noexcept
    {
        return std::abs(crossResponse(s, rate, hz));
    }

    // XFD1, exactly four IEEE binary32 little-endian fields after the magic.
    // Validation precedes canonical snapping; invalid restores are atomic.
    static bool decodeState(const void *data, std::size_t size, CrossfeedSettings &output) noexcept
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!data || size != stateSize) return false;
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        if (readLE(bytes) != 0x31444658u) return false;
        CrossfeedSettings candidate{readFloat(bytes + 4), readFloat(bytes + 8),
                                    readFloat(bytes + 12), readFloat(bytes + 16)};
        if (!validSettings(candidate)) return false;
        output = canonical(candidate);
        return true;
    }
    static bool encodeState(const CrossfeedSettings &s, std::array<std::uint8_t, stateSize> &bytes) noexcept
    {
        if (!validSettings(s)) return false;
        const auto v = canonical(s);
        writeLE(bytes.data(), 0x31444658u);
        const std::array<float, 4> fields{v.feed, v.cutoffHz, v.delayMs, v.trimDb};
        for (std::size_t n = 0; n < fields.size(); ++n)
            writeLE(bytes.data() + 4 + 4 * n, std::bit_cast<std::uint32_t>(fields[n]));
        return true;
    }
    static CrossfeedSettings canonical(const CrossfeedSettings &s) noexcept
    {
        return {snap(s.feed, 100), snap(s.cutoffHz, 1), snap(s.delayMs, 1000), snap(s.trimDb, 100)};
    }

    bool prepare(const CrossfeedSettings &s, double sampleRate) noexcept
    {
        release();
        if (!validSettings(s) || !validRate(sampleRate)) return false;
        rate = sampleRate;
        rampLength = std::max(1, int(std::round(rate * .02)));
        requested = s;
        current = target = values(s);
        prepared = true;
        return true;
    }
    bool setSettings(const CrossfeedSettings &s) noexcept
    {
        if (!prepared || !validSettings(s)) return false;
        if (s == requested) return true;
        requested = s;
        target = values(s);
        remaining = rampLength;
        for (std::size_t n = 0; n < current.size(); ++n)
            step[n] = (target[n] - current[n]) / remaining;
        return true;
    }
    std::array<double, 2> tick(double left, double right) noexcept
    {
        if (!prepared) return {};
        if (remaining > 0)
        {
            for (std::size_t n = 0; n < current.size(); ++n) current[n] += step[n];
            if (--remaining == 0) current = target; // exact identity after settling.
        }
        std::array<double, 2> input{left, right}, crossed{};
        const double p = current[2], b = (1 - p) * .5;
        const auto whole = std::size_t(std::floor(current[3]));
        const double fraction = current[3] - double(whole);
        for (std::size_t ch = 0; ch < history.size(); ++ch)
        {
            auto &h = history[ch];
            if (!std::isfinite(input[ch])) { h = {}; input[ch] = 0; }
            double y = b * (input[ch] + h.previousInput) + p * h.previousOutput;
            if (!std::isfinite(y)) { h = {}; y = 0; }
            h.previousInput = input[ch]; h.previousOutput = y;
            h.delay[position] = y;
            const auto a = (position + delayCapacity - whole) % delayCapacity;
            const auto c = (a + delayCapacity - 1) % delayCapacity;
            crossed[ch] = (1 - fraction) * h.delay[a] + fraction * h.delay[c];
        }
        position = (position + 1) % delayCapacity;
        std::array<double, 2> output{};
        for (std::size_t ch = 0; ch < output.size(); ++ch)
        {
            // Avoid arithmetic on a finite dry sample when the target is unity.
            const double y = current[0] == 0 && current[1] == 1 ? input[ch]
                : current[1] * ((1 - current[0]) * input[ch] + current[0] * crossed[1 - ch]);
            if (!std::isfinite(y) || std::abs(y) > double(std::numeric_limits<float>::max()))
            {
                history[ch] = {}; output[ch] = 0; // Fault recovery, not gain limiting.
            }
            else output[ch] = y;
        }
        return output;
    }
    void process(float *left, float *right, std::size_t frames) noexcept
    {
        if (!left || !right) return;
        for (std::size_t n = 0; n < frames; ++n)
        {
            const float dryLeft = left[n], dryRight = right[n];
            const auto output = tick(dryLeft, dryRight); // Both reads precede either write.
            const bool dry = current[0] == 0 && current[1] == 1 && prepared;
            // Preserve original float bits at unity, including subnormals and
            // signed zero under an adapter's FTZ/DAZ guard. Hidden histories
            // still advance; a nonfinite original must always be sanitized.
            left[n] = dry && finiteFloat(dryLeft) ? dryLeft : float(output[0]);
            right[n] = dry && finiteFloat(dryRight) ? dryRight : float(output[1]);
        }
    }
    // Signal history can drain independently of a parameter transition.
    void clearSignalHistory() noexcept { history = {}; position = 0; }
    bool hasHistoryAbove(double limit) const noexcept
    {
        constexpr auto magnitude = UINT64_C(0x7fffffffffffffff);
        const auto bound = std::bit_cast<std::uint64_t>(limit);
        const auto exceeds = [bound](double value)
        {
            return (std::bit_cast<std::uint64_t>(value) & magnitude) > bound;
        };
        for (const auto& channel : history)
            if (exceeds(channel.previousInput) || exceeds(channel.previousOutput)
                || std::any_of(channel.delay.begin(), channel.delay.end(), exceeds))
                return true;
        return false;
    }

    void reset() noexcept
    {
        clearSignalHistory(); remaining = 0; step = {};
        if (prepared) current = target = values(requested);
    }
    void release() noexcept
    {
        prepared = false; rate = 0; requested = {}; current = target = {0, 1, 0, 0};
        reset();
    }
    bool isPrepared() const noexcept { return prepared; }
    bool isNeutral() const noexcept { return current[0] == 0 && current[1] == 1 && remaining == 0; }

  private:
    static bool finiteFloat(float value) noexcept
    {
        return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
    }
    static float snap(float v, double scale) noexcept { return float(std::round(double(v) * scale) / scale); }
    static std::uint32_t readLE(const std::uint8_t *p) noexcept
    {
        std::uint32_t result = 0;
        for (int n = 0; n < 4; ++n) result |= std::uint32_t(p[n]) << (8 * n);
        return result;
    }
    static float readFloat(const std::uint8_t *p) noexcept { return std::bit_cast<float>(readLE(p)); }
    static void writeLE(std::uint8_t *p, std::uint32_t v) noexcept
    {
        for (int n = 0; n < 4; ++n) p[n] = std::uint8_t(v >> (8 * n));
    }
    std::array<double, 4> values(const CrossfeedSettings &s) const noexcept
    {
        return {double(s.feed) / 100., std::pow(10., double(s.trimDb) / 20.),
                pole(s.cutoffHz, rate), double(s.delayMs) * rate / 1000.};
    }
    struct History
    {
        double previousInput = 0, previousOutput = 0;
        std::array<double, delayCapacity> delay{};
    };
    std::array<History, 2> history{};
    std::array<double, 4> current{0, 1, 0, 0}, target{0, 1, 0, 0}, step{};
    CrossfeedSettings requested;
    double rate = 0;
    std::size_t position = 0;
    int rampLength = 1, remaining = 0;
    bool prepared = false;
};
} // namespace aura
