#pragma once
#include "audio/SampleRates.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace aura::measurement
{
// Callback-stream coordinates only. Callers identify the included DSP/path;
// this correlation alone never establishes hardware-clock or acoustic latency.
struct DigitalLoopback
{
    static constexpr uint32_t rate = 48000, block = 512, primaryFrames = 192000;
    static constexpr uint32_t capacity = primaryFrames + 96 * block, markerLength = 1024;
    static constexpr int search = 8192;
    static constexpr uint32_t maxPdc = 262144, graphFrames = 256, maxBlock = 8192, maxCapture = 1u << 21;
    static constexpr float amplitude = 1.0f / 1024;
    using Markers = std::array<uint32_t, 3>;
    static constexpr Markers starts{24000, 72000, 120000};
    struct Timing
    {
        uint32_t rate, block;
        static constexpr bool supports(double rate, uint32_t block, bool rack = false) noexcept
        { return supportedAudioSampleRate(rate) && block > 0 && block <= maxBlock && (!rack || block % graphFrames == 0); }
        constexpr uint32_t signalFrames() const noexcept { return 4 * rate; }
        constexpr Markers markers() const noexcept { return {rate / 2, 3 * rate / 2, 5 * rate / 2}; }
        constexpr uint32_t measurementFrames(bool rack, uint32_t pdc) const noexcept
        { return rounded(signalFrames() + (rack ? pdc + search : 0)); }
        constexpr uint32_t captureFrames(uint32_t measurementFrames) const noexcept
        { return measurementFrames + rounded(96 * DigitalLoopback::block); }
        constexpr double milliseconds(int frames) const noexcept { return frames * 1000.0 / rate; }
    private:
        constexpr uint32_t rounded(uint32_t frames) const noexcept { return ((frames + block - 1) / block) * block; }
    };
    using Stereo = std::array<std::vector<float>, 2>;
    struct Peak
    {
        bool valid = false;
        int lag = 0;
        double correlation = 0, runnerUp = 0, gain = 0, offset = 0, residualRms = 0;
    };
    struct Result
    {
        // [captured channel][reference channel][marker]
        std::array<std::array<std::array<Peak, 3>, 2>, 2> peaks{};
        std::array<int, 2> lag{};
        bool qualified = false;
    };
    static Stereo reference(uint32_t frames = capacity, const Markers& markers = starts)
    {
        Stereo source;
        if (frames > maxCapture || frames < markerLength
            || std::any_of(markers.begin(), markers.end(), [frames](auto start) { return start > frames - markerLength; })) return source;
        for (auto& channel : source) channel.resize(frames, 0);
        for (size_t channel = 0; channel < 2; ++channel)
            for (size_t marker = 0; marker < markers.size(); ++marker)
            {
                uint32_t state = 0x243f6a88u ^ (uint32_t(channel + 1) * 0x9e3779b9u)
                    ^ (uint32_t(marker + 1) * 0x85ebca6bu);
                for (uint32_t i = 0; i < markerLength; ++i)
                {
                    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                    source[channel][markers[marker] + i] = (state & 1) ? amplitude : -amplitude;
                }
            }
        return source;
    }
    static Stereo rackReference(uint32_t frames, const Markers& markers = starts)
    {
        auto source = reference(frames, markers);
        // Fixed, prospective rack-mode marker. The three-tap binomial shape
        // reduces near-Nyquist energy that ordinary oversampling FIRs remove.
        // Its exact binary coefficients preserve the quiet peak bound. The
        // unchanged direct mode retains its original per-sample PRBS.
        for (auto& channel : source)
            for (size_t i = channel.size(); i > 2; --i)
                channel[i - 1] = .25f * channel[i - 1] + .5f * channel[i - 2] + .25f * channel[i - 3];
        return source;
    }
    static Peak find(const std::vector<float>& reference, const std::vector<float>& captured, uint32_t start, int centre = 0)
    {
        Peak best;
        const auto firstFrame = int64_t(start) + centre - search;
        if (centre < 0 || centre > int(maxPdc) || firstFrame < 0 || reference.size() < size_t(start) + markerLength
            || captured.size() < size_t(firstFrame) + size_t(2 * search) + markerLength) return best;
        const auto begin = size_t(firstFrame);
        const auto length = size_t(2 * search) + markerLength;
        std::vector<double> sum(length + 1), squares(length + 1);
        double sx = 0, xx = 0;
        for (uint32_t i = 0; i < markerLength; ++i)
        {
            const double x = reference[start + i]; if (!std::isfinite(x)) return best;
            sx += x; xx += x * x;
        }
        const double varianceX = xx - sx * sx / markerLength;
        if (!(varianceX > 1e-30) || !std::isfinite(varianceX)) return best;
        for (size_t i = 0; i < length; ++i)
        {
            const double y = captured[begin + i]; if (!std::isfinite(y)) return best;
            sum[i + 1] = sum[i] + y; squares[i + 1] = squares[i] + y * y;
        }
        double bestAbsolute = -1, second = -1;
        for (int lag = -search; lag <= search; ++lag)
        {
            const auto first = size_t(lag + search);
            const double sy = sum[first + markerLength] - sum[first];
            const double yy = squares[first + markerLength] - squares[first];
            const double varianceY = yy - sy * sy / markerLength;
            if (!(varianceY > 1e-30) || !std::isfinite(varianceY)) continue;
            double xy = 0;
            for (uint32_t i = 0; i < markerLength; ++i)
                xy += double(reference[start + i]) * captured[begin + first + i];
            const double covariance = xy - sx * sy / markerLength;
            const double rho = std::clamp(covariance / std::sqrt(varianceX * varianceY), -1.0, 1.0);
            if (!std::isfinite(rho)) continue;
            const auto absolute = std::abs(rho);
            if (absolute > bestAbsolute)
            {
                second = bestAbsolute; bestAbsolute = absolute;
                best.valid = true; best.lag = centre + lag; best.correlation = rho;
                best.gain = covariance / varianceX;
                best.offset = (sy - best.gain * sx) / markerLength;
                best.residualRms = std::sqrt(std::max(0.0, varianceY - covariance * covariance / varianceX) / markerLength);
            }
            else second = std::max(second, absolute);
        }
        best.runnerUp = std::max(0.0, second);
        return best;
    }
    static Result analyse(const Stereo& reference, const Stereo& captured,
                          const Markers& markers = starts, int centre = 0, bool allowInverted = false,
                          uint32_t minimumFrames = primaryFrames)
    {
        Result result;
        for (const auto& c : captured) if (c.size() < minimumFrames) return result;
        bool okay = true;
        for (size_t input = 0; input < 2; ++input)
        {
            for (size_t source = 0; source < 2; ++source)
                for (size_t marker = 0; marker < starts.size(); ++marker)
                    result.peaks[input][source][marker] = find(reference[source], captured[input], markers[marker], centre);
            result.lag[input] = result.peaks[input][input][0].lag;
            for (size_t marker = 0; marker < starts.size(); ++marker)
            {
                const auto& direct = result.peaks[input][input][marker];
                const auto& cross = result.peaks[input][1 - input][marker];
                okay &= direct.valid && direct.lag > 0 && direct.lag > centre - search && direct.lag < centre + search
                    && direct.lag == result.lag[input] && (allowInverted ? std::abs(direct.correlation) : direct.correlation) >= .995
                    && std::abs(direct.correlation) - direct.runnerUp >= .25
                    && (!cross.valid || std::abs(cross.correlation) < .5);
            }
        }
        result.qualified = okay;
        return result;
    }
};
}
