#include "audio/FractionalAlignmentKernel.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <vector>

// A separate target may opt in to allocator fault injection. The production
// graph test executable never has its process allocator replaced by this file.
#ifdef AURA_FRACTIONAL_ALIGNMENT_STANDALONE
#include <cstdlib>
#include <iostream>
#include <new>
#ifdef _MSC_VER
#include <malloc.h>
#endif
namespace fractionalAllocation
{
thread_local bool watch = false;
thread_local std::size_t adds = 0, removes = 0;
thread_local int failAfter = -1;
void count()
{
    if (watch) ++adds;
    if (failAfter >= 0 && failAfter-- == 0) throw std::bad_alloc();
}
void* get(std::size_t bytes)
{
    count();
    if (auto* value = std::malloc(std::max(std::size_t(1), bytes))) return value;
    throw std::bad_alloc();
}
void put(void* value) noexcept { if (value && watch) ++removes; std::free(value); }
void* aligned(std::size_t bytes, std::size_t alignment)
{
    count();
#ifdef _MSC_VER
    if (auto* value = _aligned_malloc(std::max(std::size_t(1), bytes), alignment)) return value;
#else
    void* value = nullptr;
    if (posix_memalign(&value, alignment, std::max(std::size_t(1), bytes)) == 0) return value;
#endif
    throw std::bad_alloc();
}
void putAligned(void* value) noexcept
{
    if (value && watch) ++removes;
#ifdef _MSC_VER
    _aligned_free(value);
#else
    std::free(value);
#endif
}
}
void* operator new(std::size_t bytes) { return fractionalAllocation::get(bytes); }
void* operator new[](std::size_t bytes) { return fractionalAllocation::get(bytes); }
void operator delete(void* value) noexcept { fractionalAllocation::put(value); }
void operator delete[](void* value) noexcept { fractionalAllocation::put(value); }
void operator delete(void* value, std::size_t) noexcept { fractionalAllocation::put(value); }
void operator delete[](void* value, std::size_t) noexcept { fractionalAllocation::put(value); }
void* operator new(std::size_t bytes, std::align_val_t alignment) { return fractionalAllocation::aligned(bytes, std::size_t(alignment)); }
void* operator new[](std::size_t bytes, std::align_val_t alignment) { return fractionalAllocation::aligned(bytes, std::size_t(alignment)); }
void operator delete(void* value, std::align_val_t) noexcept { fractionalAllocation::putAligned(value); }
void operator delete[](void* value, std::align_val_t) noexcept { fractionalAllocation::putAligned(value); }
void operator delete(void* value, std::size_t, std::align_val_t) noexcept { fractionalAllocation::putAligned(value); }
void operator delete[](void* value, std::size_t, std::align_val_t) noexcept { fractionalAllocation::putAligned(value); }
#endif

namespace aura
{
namespace
{
using Stereo = std::array<std::vector<float>, 2>;
Stereo source(std::size_t frames)
{
    Stereo result; for (auto& channel : result) channel.resize(frames);
    std::uint32_t seed = 0x54b28f31u;
    for (std::size_t n = 0; n < frames; ++n) for (auto& channel : result)
    { seed = 1664525u * seed + 1013904223u; channel[n] = float((double(seed) / 4294967296. - .5) * .6); }
    return result;
}
bool sameBits(const Stereo& a, const Stereo& b)
{
    for (std::size_t channel = 0; channel < 2; ++channel)
    {
        if (a[channel].size() != b[channel].size()) return false;
        for (std::size_t n = 0; n < a[channel].size(); ++n)
            if (std::bit_cast<std::uint32_t>(a[channel][n]) != std::bit_cast<std::uint32_t>(b[channel][n])) return false;
    }
    return true;
}
double maximumError(const Stereo& a, const Stereo& b)
{
    double result = 0;
    for (std::size_t channel = 0; channel < 2; ++channel) for (std::size_t n = 0; n < a[channel].size(); ++n)
    {
        if (!std::isfinite(a[channel][n]) || !std::isfinite(b[channel][n])) return std::numeric_limits<double>::infinity();
        result = std::max(result, std::abs(double(a[channel][n]) - double(b[channel][n])));
    }
    return result;
}
void process(FractionalAlignmentKernel& kernel, Stereo& data, std::size_t first, std::size_t frames, bool packets)
{
    const std::array<std::size_t, 8> sizes{1, 17, 3, 256, 127, 509, 7, 1024};
    std::size_t packet = 0;
    for (std::size_t n = 0; n < frames;)
    {
        const auto count = std::min(frames - n, packets ? sizes[packet++ % sizes.size()] : frames);
        kernel.process(data[0].data() + first + n, data[1].data() + first + n, count); n += count;
    }
}
double intended(float milliseconds, double rate)
{
    // Independent target specification: canonical milliseconds are binary32.
    const auto canonical = float(std::round(double(milliseconds) * 1000.) / 1000.);
    return double(canonical) * rate / 1000.;
}
Stereo impulse(FractionalAlignmentKernel& kernel, std::size_t frames)
{
    Stereo data; for (auto& channel : data) { channel.resize(frames); channel[0] = 1; }
    process(kernel, data, 0, frames, true); return data;
}
ChannelAlignmentSettings delays(float left, float right)
{ ChannelAlignmentSettings value; value.leftDelayMs = left; value.rightDelayMs = right; return value; }
}

juce::var runFractionalAlignmentKernelTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed, double metric = 0, double limit = 0)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("metric", metric); item->setProperty("limit", limit); cases.add(juce::var(item));
        if (!passed) ++failed;
    };
    double allMagnitudeError = 0, allDelayError = 0;
    for (const auto nominal : internalProcessingSampleRates)
    {
        const double rate = double(nominal); const auto label = juce::String(int(nominal));
        const auto maximumLag = std::size_t(std::ceil(rate * .02)) + 128;
        FractionalAlignmentKernel neutral;
        const bool ready = neutral.prepare({}, rate);
        auto quiet = source(maximumLag + 513); const auto original = quiet;
        process(neutral, quiet, 0, quiet[0].size(), true);
        bool exact = ready && neutral.latencyFrames() == 64 && neutral.requiredHistorySamples() == maximumLag;
        for (std::size_t channel = 0; channel < 2; ++channel) for (std::size_t n = 0; n < quiet[channel].size(); ++n)
        {
            const float expected = n < 64 ? 0 : original[channel][n - 64];
            exact &= std::bit_cast<std::uint32_t>(quiet[channel][n]) == std::bit_cast<std::uint32_t>(expected);
        }
        check("Exact neutral common 64-sample delay and conservative history " + label, exact);

        FractionalAlignmentKernel maximum;
        const bool maximumReady = maximum.prepare(delays(20, 10), rate);
        const auto response = impulse(maximum, maximumLag + 257);
        bool fullImpulse = maximumReady;
        for (std::size_t channel = 0; channel < 2; ++channel) for (std::size_t n = 0; n < response[channel].size(); ++n)
        {
            const auto location = std::size_t(rate * (channel == 0 ? .02 : .01)) + 64;
            fullImpulse &= response[channel][n] == (n == location ? 1.f : 0.f);
        }
        check("Full 20ms maximum and independent integer stereo impulse/tail " + label, fullImpulse);

        double magnitudeError = 0, phaseDelayError = 0; bool finite = true, fullTail = true, offTable = false;
        for (const float milliseconds : {.001f, .007f, .137f, .371f, 1.137f, 3.731f, 12.347f, 19.999f})
        {
            FractionalAlignmentKernel kernel;
            finite &= kernel.prepare(delays(milliseconds, milliseconds), rate);
            const auto h = impulse(kernel, maximumLag + 257);
            const double target = intended(milliseconds, rate), totalDelay = 64 + target;
            const auto first = std::size_t(std::floor(target));
            const double phaseCoordinate = (target - std::floor(target)) * 1024;
            offTable |= std::abs(phaseCoordinate - std::round(phaseCoordinate)) > 1e-6;
            for (std::size_t n = first + 129; n < h[0].size(); ++n) fullTail &= h[0][n] == 0 && h[1][n] == 0;
            // Transform the actual emitted float impulse; the reference is the
            // analytic ideal delay, independent of the FIR/table construction.
            for (int bin = 0; bin <= 80; ++bin)
            {
                const double hz = 20 * std::pow(1000., double(bin) / 80.);
                const double omega = 2 * std::numbers::pi_v<double> * hz / rate;
                std::complex<double> actual{};
                for (std::size_t tap = 0; tap < 129; ++tap)
                    actual += double(h[0][first + tap]) * std::polar(1., -omega * double(first + tap));
                const auto normalized = actual * std::polar(1., omega * totalDelay);
                const double db = 20 * std::log10(std::abs(actual));
                const double delayError = std::abs(std::arg(normalized) / omega);
                finite &= std::isfinite(db) && std::isfinite(delayError);
                magnitudeError = std::max(magnitudeError, std::abs(db)); phaseDelayError = std::max(phaseDelayError, delayError);
            }
        }
        allMagnitudeError = std::max(allMagnitudeError, magnitudeError); allDelayError = std::max(allDelayError, phaseDelayError);
        check("Actual float impulse 20Hz..20kHz analytic magnitude incl off-table fractions " + label,
            finite && offTable && magnitudeError <= .001, magnitudeError, .001);
        check("Actual float impulse analytic phase-delay error in samples " + label,
            finite && phaseDelayError <= .001, phaseDelayError, .001);
        check("Fractional FIR full zero-extended tail is finite and terminates " + label, fullTail);

        const auto settings = delays(.137f, 19.999f); FractionalAlignmentKernel split, whole;
        bool partition = split.prepare(settings, rate) && whole.prepare(settings, rate);
        auto a = source(maximumLag + 517), b = a;
        process(split, a, 0, a[0].size(), true); process(whole, b, 0, b[0].size(), false);
        check("Stable irregular packets match whole callback bitwise " + label, partition && sameBits(a, b));
        split.reset(); auto resetAudio = source(maximumLag + 517); process(split, resetAudio, 0, resetAudio[0].size(), true);
        check("Reset empties history while retaining exact requested target " + label, sameBits(resetAudio, b));
    }
    // Exact integer branches must not convert float bits through double sums.
    const std::array<std::uint32_t, 12> bits{0, 0x80000000u, 1, 0x80000001u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0xff7fffffu};
    for (const float milliseconds : {0.f, 10.f, 20.f}) for (const bool invert : {false, true})
    {
        auto settings = delays(milliseconds, milliseconds); settings.leftInvert = settings.rightInvert = invert;
        FractionalAlignmentKernel kernel; bool exact = kernel.prepare(settings, 48000);
        const auto shift = std::size_t(double(milliseconds) * 48) + 64;
        Stereo data; for (auto& channel : data)
        {
            channel.resize(shift + 257);
            for (std::size_t n = 0; n < bits.size(); ++n) channel[n] = std::bit_cast<float>(bits[n]);
        }
        process(kernel, data, 0, data[0].size(), true);
        for (const auto& channel : data) for (std::size_t n = 0; n < channel.size(); ++n)
        {
            auto expected = n >= shift && n < shift + bits.size() ? bits[n - shift] : 0u;
            if (invert) expected ^= 0x80000000u;
            exact &= std::bit_cast<std::uint32_t>(channel[n]) == expected;
        }
        check("Integer unity/polarity preserves zeros subnormals and finite extrema " + juce::String(milliseconds) + (invert ? " inverted" : " unity"), exact);
    }
    for (const double rate : {48000., 384000.})
    {
        const auto ramp = std::size_t(std::round(rate * .02)), history = std::size_t(std::ceil(rate * .02)) + 128;
        const auto start = history + 137, total = start + 3 * ramp + 513;
        const std::array<ChannelAlignmentSettings, 3> targets{delays(.137f, 3.731f), delays(1.137f, 0), delays(.007f, 19.999f)};
        const auto x = source(total); std::array<Stereo, 3> reference;
        bool ready = true;
        for (std::size_t identity = 0; identity < reference.size(); ++identity)
        {
            FractionalAlignmentKernel warm; ready &= warm.prepare(targets[identity], rate);
            reference[identity] = x; process(warm, reference[identity], 0, total, false);
        }
        const auto render = [&](bool packets)
        {
            FractionalAlignmentKernel moving; ready &= moving.prepare(targets[0], rate); auto output = x;
            process(moving, output, 0, start, packets); ready &= moving.setSettings(targets[1]);
            // An empty call cannot start or shorten a queued transition.
            moving.process(output[0].data() + start, output[1].data() + start, 0);
            const auto a = std::max(std::size_t(1), ramp / 7), b = std::max(std::size_t(1), ramp / 9);
            process(moving, output, start, a, packets); ready &= moving.setSettings(targets[0]);
            process(moving, output, start + a, b, packets); ready &= moving.setSettings(targets[2]);
            process(moving, output, start + a + b, 2 * ramp - a - b, packets);
            ready &= moving.setSettings(targets[0]); process(moving, output, start + 2 * ramp, total - start - 2 * ramp, packets);
            return output;
        };
        const auto actual = render(true), whole = render(false); double fadeError = 0;
        for (std::size_t channel = 0; channel < 2; ++channel) for (std::size_t n = 0; n < total; ++n)
        {
            float expected = reference[0][channel][n];
            if (n >= start)
            {
                const auto stage = std::min(std::size_t(2), (n - start) / ramp);
                const std::array<std::size_t, 3> from{0, 1, 2}, to{1, 2, 0};
                const auto elapsed = std::min(ramp, n - start - stage * ramp + 1);
                const double blend = double(elapsed) / double(ramp);
                expected = elapsed == ramp ? reference[to[stage]][channel][n]
                    : float((1 - blend) * double(reference[from[stage]][channel][n]) + blend * double(reference[to[stage]][channel][n]));
            }
            fadeError = std::max(fadeError, std::abs(double(actual[channel][n]) - double(expected)));
        }
        check("Warm full-history A B C A crossfade with latest queued target " + juce::String(int(rate)), ready && fadeError == 0, fadeError, 0);
        check("Live retarget and empty calls are packet invariant " + juce::String(int(rate)), sameBits(actual, whole));
        FractionalAlignmentKernel reset; ready = reset.prepare(targets[0], rate);
        auto warmed = x; process(reset, warmed, 0, start, true); ready &= reset.setSettings(targets[1]);
        process(reset, warmed, start, 13, true); ready &= reset.setSettings(targets[2]); reset.reset();
        auto cleared = x; process(reset, cleared, 0, total, true);
        check("Reset midfade clears history and settles latest queued target " + juce::String(int(rate)), ready && sameBits(cleared, reference[2]));
    }
    {
        const double rate = 48000; const auto x = source(3103); auto actual = x, expected = x;
        auto initial = delays(.137f, 1.137f); initial.leftGainDb = -3.21f; initial.rightGainDb = 2.13f; initial.rightInvert = true;
        FractionalAlignmentKernel combined, fractional;
        auto gain = std::make_unique<ChannelAlignmentKernel>();
        auto justDelay = initial; justDelay.leftGainDb = justDelay.rightGainDb = 0; justDelay.rightInvert = false;
        auto justGain = initial; justGain.leftDelayMs = justGain.rightDelayMs = 0;
        bool ready = combined.prepare(initial, rate) && fractional.prepare(justDelay, rate) && gain->prepare(justGain, rate);
        process(combined, actual, 0, 137, true); process(fractional, expected, 0, 137, true);
        gain->process(expected[0].data(), expected[1].data(), 137);
        initial.leftGainDb = -24; initial.rightInvert = false;
        justGain = initial; justGain.leftDelayMs = justGain.rightDelayMs = 0;
        ready &= combined.setSettings(initial) && gain->setSettings(justGain);
        process(combined, actual, 137, actual[0].size() - 137, true); process(fractional, expected, 137, expected[0].size() - 137, true);
        gain->process(expected[0].data() + 137, expected[1].data() + 137, expected[0].size() - 137);
        check("Gain/polarity reuse exactly matches zero-delay legacy oracle after fractional FIR", ready && sameBits(actual, expected), maximumError(actual, expected), 0);
    }
    {
        FractionalAlignmentKernel core;
        auto data = source(257); core.process(data[0].data(), data[1].data(), data[0].size());
        bool silent = true; for (const auto& channel : data) for (const auto sample : channel) silent &= sample == 0;
        check("Unprepared output fails closed with zero latency/history", silent && !core.isPrepared() && !core.latencyFrames() && !core.requiredHistorySamples());
        bool rejected = true;
        for (const double rate : {0., 8000., 48000.5, 352800.5, 768000., std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
            rejected &= !core.prepare({}, rate) && !core.isPrepared() && FractionalAlignmentKernel::targetDelaySamples(0, rate) == -1;
        check("Unsupported and nonfinite rates invalidate preparation", rejected);
        bool valid = core.prepare(delays(.137f, .137f), 48000);
        const auto x = source(2303); auto a = x, b = x;
        FractionalAlignmentKernel reference; valid &= reference.prepare(delays(.137f, .137f), 48000);
        core.process(nullptr, a[1].data(), 73); core.process(a[0].data(), nullptr, 73);
        process(core, a, 0, a[0].size(), true); process(reference, b, 0, b[0].size(), true);
        check("Null-channel calls do not mutate or advance history", valid && sameBits(a, b));
        auto invalid = delays(.137f, .137f); invalid.leftDelayMs = std::numeric_limits<float>::quiet_NaN();
        valid &= !core.setSettings(invalid); invalid.leftDelayMs = 20.001f; valid &= !core.setSettings(invalid);
        core.reset(); reference.reset(); a = x; b = x; process(core, a, 0, a[0].size(), true); process(reference, b, 0, b[0].size(), true);
        check("Invalid live settings preserve previous target atomically", valid && sameBits(a, b));
        Stereo faults; for (auto& channel : faults) channel.resize(2503);
        faults[0][0] = std::numeric_limits<float>::quiet_NaN(); faults[1][0] = std::numeric_limits<float>::infinity();
        faults[0][100] = -std::numeric_limits<float>::infinity(); core.reset(); process(core, faults, 0, faults[0].size(), true);
        silent = true; for (const auto& channel : faults) for (const auto sample : channel) silent &= sample == 0;
        check("Nonfinite input clears affected FIR history without delayed poison", silent);
        core.reset(); auto huge = source(2503); for (auto& channel : huge)
            for (std::size_t n = 0; n < 140; ++n) channel[n] = n % 2 ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        process(core, huge, 0, huge[0].size(), true); bool finite = true;
        for (const auto& channel : huge) for (const auto sample : channel) finite &= std::isfinite(sample);
        check("Finite extreme FIR output overflow fails safe", finite);
        core.release(); check("Release invalidates all prepared state", !core.isPrepared() && !core.latencyFrames() && !core.requiredHistorySamples());
        invalid = {}; invalid.leftGainDb = 7;
        check("Invalid preparation fails without retaining prior state", !core.prepare(invalid, 48000) && !core.isPrepared());
    }
#ifdef AURA_FRACTIONAL_ALIGNMENT_STANDALONE
    {
        FractionalAlignmentKernel core;
        fractionalAllocation::adds = fractionalAllocation::removes = 0; fractionalAllocation::watch = true;
        bool good = core.prepare(delays(.137f, 19.999f), 384000); fractionalAllocation::watch = false;
        const auto allocations = fractionalAllocation::adds;
        for (std::size_t fail = 0; fail < allocations; ++fail)
        {
            fractionalAllocation::failAfter = int(fail); const bool accepted = core.prepare({}, 48000); fractionalAllocation::failAfter = -1;
            good &= !accepted && !core.isPrepared() && !core.latencyFrames() && !core.requiredHistorySamples();
            good &= core.prepare(delays(.137f, 19.999f), 384000);
        }
        check("Every prepare allocation failure invalidates and permits recovery", good && allocations > 0, double(allocations));
        auto data = source(21003); auto settings = delays(.007f, 1.137f); settings.leftGainDb = -3; settings.rightInvert = true;
        fractionalAllocation::adds = fractionalAllocation::removes = 0; fractionalAllocation::watch = true;
        good = core.setSettings(settings); process(core, data, 0, data[0].size(), true); core.reset();
        fractionalAllocation::watch = false;
        check("Live coefficient selection process and reset allocate/free nothing", good && !fractionalAllocation::adds && !fractionalAllocation::removes,
            double(fractionalAllocation::adds + fractionalAllocation::removes), 0);
    }
#endif
    auto* result = new juce::DynamicObject(); result->setProperty("failed", failed); result->setProperty("count", cases.size());
    result->setProperty("maximumMagnitudeErrorDb", allMagnitudeError); result->setProperty("maximumPhaseDelayErrorSamples", allDelayError);
    result->setProperty("cases", juce::var(cases)); result->setProperty("claimLimit",
        "Synthetic static 20Hz..20kHz finite-FIR approximation and portable lifecycle/transition evidence. "
        "Transitions can comb; no Nyquist-wide ideal delay, arbitrary phase interpolation theorem, acoustic alignment or hardware deadline claim.");
    return juce::var(result);
}
}
#ifdef AURA_FRACTIONAL_ALIGNMENT_STANDALONE
int main()
{
    const auto result = aura::runFractionalAlignmentKernelTests();
    std::cout << juce::JSON::toString(result, true).toStdString() << '\n';
    return int(result["failed"]) ? 1 : 0;
}
#endif
