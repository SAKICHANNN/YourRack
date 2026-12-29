#include "FractionalAlignmentKernel.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

namespace aura
{
namespace
{
constexpr std::size_t taps = 129, phases = 1024, commonDelay = 64;
using Coefficients = std::array<double, taps>;
bool finiteFloat(float value) noexcept
{ return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u; }
ChannelAlignmentSettings gainOnly(ChannelAlignmentSettings value) noexcept
{ value.leftDelayMs = value.rightDelayMs = 0; return value; }
}
struct FractionalAlignmentKernel::State
{
    struct Target
    {
        double samples = 0;
        std::size_t whole = 0;
        bool integer = true;
        Coefficients coefficients{};
    };
    struct Channel
    {
        std::vector<float> history;
        Target current, next, queued;
        std::size_t remaining = 0;
    };
    std::vector<Coefficients> table;
    std::array<Channel, 2> channels;
    ChannelAlignmentKernel gains;
    ChannelAlignmentSettings requested;
    double rate = 0;
    std::size_t position = 0, rampLength = 1, maximumLag = 0;

    void buildTable()
    {
        table.resize(phases + 1);
        for (std::size_t phase = 0; phase <= phases; ++phase)
        {
            auto& row = table[phase];
            // The two exact endpoints also keep interpolation continuous at a
            // whole-sample rollover, without sin(pi*n) numerical residue.
            if (phase == 0 || phase == phases)
            { row.fill(0); row[commonDelay + (phase == phases ? 1u : 0u)] = 1; continue; }
            const double fraction = double(phase) / double(phases);
            double sum = 0;
            for (std::size_t tap = 0; tap < taps; ++tap)
            {
                const double angle = 2 * std::numbers::pi_v<double> * double(tap) / double(taps - 1);
                const double window = .35875 - .48829 * std::cos(angle)
                    + .14128 * std::cos(2 * angle) - .01168 * std::cos(3 * angle);
                const double distance = double(tap) - double(commonDelay) - fraction;
                row[tap] = window * std::sin(std::numbers::pi_v<double> * distance)
                    / (std::numbers::pi_v<double> * distance);
                sum += row[tap];
            }
            for (auto& coefficient : row) coefficient /= sum;
        }
    }
    Target target(float milliseconds) const noexcept
    {
        Target result;
        result.samples = FractionalAlignmentKernel::targetDelaySamples(milliseconds, rate);
        result.whole = std::size_t(std::floor(result.samples));
        const double fraction = result.samples - double(result.whole);
        result.integer = fraction == 0;
        if (result.integer) return result;
        const double coordinate = fraction * double(phases);
        const auto lower = std::min(std::size_t(coordinate), phases - 1);
        const double blend = coordinate - double(lower);
        for (std::size_t tap = 0; tap < taps; ++tap)
            result.coefficients[tap] = table[lower][tap]
                + blend * (table[lower + 1][tap] - table[lower][tap]);
        return result;
    }
    double read(const Channel& channel, const Target& response) const noexcept
    {
        const auto size = channel.history.size();
        auto index = (position + size - response.whole) % size;
        double result = 0;
        for (std::size_t tap = 0; tap < taps; ++tap)
        {
            result += response.coefficients[tap] * double(channel.history[index]);
            if (index == 0) index = size;
            --index;
        }
        return result;
    }
    float response(const Channel& channel, const Target& value) const noexcept
    {
        if (value.integer)
            return channel.history[(position + channel.history.size() - commonDelay - value.whole) % channel.history.size()];
        const double output = read(channel, value);
        return std::isfinite(output) && std::abs(output) <= double(std::numeric_limits<float>::max())
            ? float(output) : std::numeric_limits<float>::quiet_NaN();
    }
    float tick(Channel& channel, float input) noexcept
    {
        if (!finiteFloat(input))
        { std::fill(channel.history.begin(), channel.history.end(), 0.f); input = 0; }
        channel.history[position] = input;
        if (!channel.remaining && channel.queued.samples != channel.current.samples)
        { channel.next = channel.queued; channel.remaining = rampLength; }
        float output = response(channel, channel.current);
        if (channel.remaining)
        {
            const float next = response(channel, channel.next);
            const double blend = double(rampLength - channel.remaining + 1) / double(rampLength);
            output = channel.remaining == 1 ? next : float((1 - blend) * double(output) + blend * double(next));
            if (--channel.remaining == 0) channel.current = channel.next;
        }
        if (!finiteFloat(output))
        { std::fill(channel.history.begin(), channel.history.end(), 0.f); return 0; }
        return output;
    }
    void clear() noexcept
    {
        position = 0;
        for (auto& channel : channels)
        {
            std::fill(channel.history.begin(), channel.history.end(), 0.f);
            channel.current = channel.queued; channel.next = channel.current; channel.remaining = 0;
        }
        gains.reset();
    }
};
FractionalAlignmentKernel::FractionalAlignmentKernel() = default;
FractionalAlignmentKernel::~FractionalAlignmentKernel() = default;
double FractionalAlignmentKernel::targetDelaySamples(float milliseconds, double rate) noexcept
{
    ChannelAlignmentSettings settings; settings.leftDelayMs = milliseconds;
    if (!ChannelAlignmentKernel::validRate(rate) || !ChannelAlignmentKernel::validSettings(settings)) return -1;
    return double(ChannelAlignmentKernel::canonical(settings).leftDelayMs) * rate / 1000.;
}
bool FractionalAlignmentKernel::prepare(const ChannelAlignmentSettings& settings, double rate) noexcept
{
    release();
    if (!ChannelAlignmentKernel::validSettings(settings) || !ChannelAlignmentKernel::validRate(rate)) return false;
    try
    {
        auto prepared = std::make_unique<State>();
        prepared->rate = rate;
        prepared->requested = ChannelAlignmentKernel::canonical(settings);
        prepared->maximumLag = std::size_t(std::ceil(rate * .02)) + taps - 1;
        prepared->rampLength = std::max(std::size_t(1), std::size_t(std::round(rate * .02)));
        prepared->buildTable();
        const std::array<float, 2> delays{prepared->requested.leftDelayMs, prepared->requested.rightDelayMs};
        for (std::size_t channel = 0; channel < 2; ++channel)
        {
            prepared->channels[channel].history.resize(prepared->maximumLag + 1);
            prepared->channels[channel].queued = prepared->target(delays[channel]);
        }
        if (!prepared->gains.prepare(gainOnly(prepared->requested), rate)) return false;
        prepared->clear(); state = std::move(prepared); return true;
    }
    catch (...) { return false; }
}
bool FractionalAlignmentKernel::setSettings(const ChannelAlignmentSettings& settings) noexcept
{
    if (!state || !ChannelAlignmentKernel::validSettings(settings)) return false;
    const auto value = ChannelAlignmentKernel::canonical(settings);
    if (value == state->requested) return true;
    if (gainOnly(value) != gainOnly(state->requested) && !state->gains.setSettings(gainOnly(value))) return false;
    if (value.leftDelayMs != state->requested.leftDelayMs) state->channels[0].queued = state->target(value.leftDelayMs);
    if (value.rightDelayMs != state->requested.rightDelayMs) state->channels[1].queued = state->target(value.rightDelayMs);
    state->requested = value; return true;
}
void FractionalAlignmentKernel::process(float* left, float* right, std::size_t frames) noexcept
{
    if (!left || !right) return;
    if (!state) { std::fill_n(left, frames, 0.f); std::fill_n(right, frames, 0.f); return; }
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const std::array<float, 2> input{left[frame], right[frame]};
        const auto a = state->tick(state->channels[0], input[0]);
        const auto b = state->tick(state->channels[1], input[1]);
        left[frame] = a; right[frame] = b;
        if (++state->position == state->maximumLag + 1) state->position = 0;
    }
    state->gains.process(left, right, frames);
}
void FractionalAlignmentKernel::reset() noexcept { if (state) state->clear(); }
void FractionalAlignmentKernel::release() noexcept { state.reset(); }
bool FractionalAlignmentKernel::isPrepared() const noexcept { return bool(state); }
std::uint32_t FractionalAlignmentKernel::latencyFrames() const noexcept { return state ? std::uint32_t(commonDelay) : 0; }
std::size_t FractionalAlignmentKernel::requiredHistorySamples() const noexcept { return state ? state->maximumLag : 0; }
}
