#include "audio/LoudnessMeter.h"
#ifndef AURA_LOUDNESS_TEST_STANDALONE
#include <juce_core/juce_core.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <complex>
#include <iostream>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace aura {
namespace {
using Stereo = std::array<std::vector<float>, 2>;
struct TestCase { std::string name; bool passed; };
struct TestResults { std::vector<TestCase> cases; int failed = 0; double maximumAnchorErrorDb = 0; };
constexpr double pi = std::numbers::pi;
Stereo silence(std::size_t frames) { return {std::vector<float>(frames), std::vector<float>(frames)}; }
Stereo tone(double rate, double seconds, double hz, double amplitude, double rightGain = 0) {
    auto audio = silence(std::size_t(rate * seconds));
    for (std::size_t i = 0; i < audio[0].size(); ++i) {
        audio[0][i] = float(amplitude * std::sin(2 * pi * hz * double(i) / rate));
        audio[1][i] = float(rightGain * double(audio[0][i]));
    }
    return audio;
}
bool sameBits(const Stereo& a, const Stereo& b) {
    for (std::size_t ear = 0; ear < 2; ++ear) {
        if (a[ear].size() != b[ear].size()) return false;
        for (std::size_t i = 0; i < a[ear].size(); ++i)
            if (std::bit_cast<uint32_t>(a[ear][i]) != std::bit_cast<uint32_t>(b[ear][i])) return false;
    }
    return true;
}
bool equal(const LoudnessObservation& a, const LoudnessObservation& b) {
    return a.frames == b.frames && a.publication == b.publication
        && a.resetGeneration == b.resetGeneration
        && a.momentaryReady == b.momentaryReady && a.shortTermReady == b.shortTermReady
        && a.momentaryValid == b.momentaryValid && a.shortTermValid == b.shortTermValid
        && std::bit_cast<uint64_t>(a.momentaryLufs) == std::bit_cast<uint64_t>(b.momentaryLufs)
        && std::bit_cast<uint64_t>(a.shortTermLufs) == std::bit_cast<uint64_t>(b.shortTermLufs)
        && a.integratedReady == b.integratedReady && a.integratedValid == b.integratedValid
        && a.integratedFull == b.integratedFull
        && std::bit_cast<uint64_t>(a.integratedLufs) == std::bit_cast<uint64_t>(b.integratedLufs);
}
LoudnessObservation observe(const LoudnessMeter& meter) {
    LoudnessObservation result;
    if (!meter.read(result)) throw std::runtime_error("single-owner read failed");
    return result;
}
void feed(LoudnessMeter& meter, const Stereo& audio, std::size_t first, std::size_t last, bool split = false) {
    constexpr std::array<std::size_t, 8> sizes{1, 7, 127, 8192, 31, 509, 256, 17};
    std::size_t packet = 0;
    while (first < last) {
        const auto size = std::min(split ? sizes[packet++ % sizes.size()] : last - first, last - first);
        meter.process(audio[0].data() + first, audio[1].data() + first, size); first += size;
    }
}
// Frequency-domain oracle: the published 48 kHz ITU table, evaluated directly
// at z=exp(jw). No production coefficient design or filter state is reused.
double publishedTableToneLufs(double hz, double amplitude) {
    const auto z = std::polar(1., -2 * pi * hz / 48000.);
    const auto shelf = (1.53512485958697 - 2.69169618940638 * z + 1.19839281085285 * z * z)
                     / (1. - 1.69065929318241 * z + .73248077421585 * z * z);
    const auto rlb = (1. - 2. * z + z * z) / (1. - 1.99004745483398 * z + .99007225036621 * z * z);
    return -.691 + 10 * std::log10(amplitude * amplitude * .5 * std::norm(shelf * rlb));
}
// Independent direct-form-I long-double convolution recurrence at 48 kHz.
// Production uses double transposed direct-form-II and 100 ms ring bins.
struct ReferenceBiquad {
    long double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    long double run(long double x, const std::array<long double, 5>& c) {
        const auto y = c[0] * x + c[1] * x1 + c[2] * x2 - c[3] * y1 - c[4] * y2;
        x2 = x1; x1 = x; y2 = y1; y1 = y; return y;
    }
};
std::vector<long double> referenceEnergy(const Stereo& audio) {
    constexpr std::array<long double, 5> shelf{1.53512485958697L, -2.69169618940638L, 1.19839281085285L,
                                            -1.69065929318241L, .73248077421585L};
    constexpr std::array<long double, 5> rlb{1, -2, 1, -1.99004745483398L, .99007225036621L};
    std::array<std::array<ReferenceBiquad, 2>, 2> filters{};
    std::vector<long double> energy(audio[0].size());
    for (std::size_t i = 0; i < energy.size(); ++i) for (std::size_t ear = 0; ear < 2; ++ear) {
        const auto y = filters[ear][1].run(filters[ear][0].run(audio[ear][i], shelf), rlb);
        energy[i] += y * y;
    }
    return energy;
}
double referenceWindow(const std::vector<long double>& energy, std::size_t end, std::size_t length) {
    long double sum = 0;
    for (std::size_t i = end - length; i < end; ++i) sum += energy[i];
    return double(-.691L + 10.L * std::log10(sum / static_cast<long double>(length)));
}
TestResults runPortableLoudnessTests() {
    TestResults results;
    const auto check = [&](std::string name, bool passed) {
        results.cases.push_back({std::move(name), passed}); if (!passed) ++results.failed;
    };
    LoudnessMeter fresh;
    auto initial = observe(fresh);
    check("new meter is unprepared and both windows are unready", !fresh.prepared() && initial.frames == 0
          && !initial.momentaryReady && !initial.shortTermReady && !initial.momentaryValid && !initial.shortTermValid);
    fresh.process(nullptr, nullptr, 0);
    check("unprepared and empty processing preserve publication", equal(initial, observe(fresh)));
    for (double rate : {0., -48000., 44101., 48000.5, 22050., 768000.,
                       std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
        check("reject unsupported or nonfinite sample rate", !fresh.prepare(rate) && !fresh.prepared()
              && observe(fresh).frames == 0 && !observe(fresh).momentaryReady);

    for (auto nominal : internalProcessingSampleRates) {
        const double rate = double(nominal); const std::size_t bin = nominal / 10;
        const auto suffix = " at " + std::to_string(nominal) + " Hz";
        LoudnessMeter clock; check("prepare exact internal rate" + suffix, clock.prepare(rate) && clock.prepared());
        const auto quiet = silence(bin * 31 + 1);
        const auto zero = observe(clock);
        clock.process(nullptr, nullptr, 0);
        clock.process(nullptr, quiet[1].data(), 10);
        check("zero count and null buffers are harmless" + suffix, equal(zero, observe(clock)));
        feed(clock, quiet, 0, bin - 1);
        check("no publication before first exact tick" + suffix, equal(zero, observe(clock)));
        feed(clock, quiet, bin - 1, bin);
        auto tick = observe(clock);
        check("first tick publishes exact frame count" + suffix, tick.frames == bin && tick.publication == zero.publication + 2
              && !tick.momentaryReady && !tick.shortTermReady);
        feed(clock, quiet, bin, bin * 4 - 1);
        check("momentary remains unready until 400 ms" + suffix, !observe(clock).momentaryReady);
        feed(clock, quiet, bin * 4 - 1, bin * 4);
        tick = observe(clock);
        check("400 ms silence is ready valid negative infinity" + suffix, tick.frames == bin * 4 && tick.momentaryReady
              && tick.momentaryValid && tick.momentaryLufs == -std::numeric_limits<double>::infinity() && !tick.shortTermReady);
        check("integrated silence begins at 400 ms without invented loudness" + suffix,
              tick.integratedReady && tick.integratedValid && !tick.integratedFull
              && tick.integratedLufs == -std::numeric_limits<double>::infinity());
        feed(clock, quiet, bin * 4, bin * 30 - 1);
        check("short term remains unready until 3 s" + suffix, !observe(clock).shortTermReady);
        feed(clock, quiet, bin * 30 - 1, bin * 30);
        tick = observe(clock);
        check("3 s silence is ready valid negative infinity" + suffix, tick.frames == bin * 30 && tick.shortTermReady
              && tick.shortTermValid && tick.shortTermLufs == -std::numeric_limits<double>::infinity()
              && tick.publication == zero.publication + 60);
        feed(clock, quiet, bin * 30, bin * 31 + 1);
        check("partial next bin retains last exact tick" + suffix, observe(clock).frames == bin * 31);
        clock.reset(); tick = observe(clock);
        check("owner reset clears windows but preserves preparation" + suffix, clock.prepared() && tick.frames == 0
              && !tick.momentaryReady && !tick.shortTermReady && !tick.momentaryValid && !tick.shortTermValid);
        feed(clock, quiet, 0, bin * 4);
        check("reset starts a new 400 ms window" + suffix, observe(clock).momentaryValid && !observe(clock).shortTermReady);
        clock.release(); tick = observe(clock);
        check("release empties and disables processing" + suffix, !clock.prepared() && tick.frames == 0 && !tick.momentaryReady);

        for (double hz : {20., 100., 997., 4000., 10000.}) {
            LoudnessMeter meter; meter.prepare(rate);
            const auto audio = tone(rate, 3.2, hz, .5);
            feed(meter, audio, 0, audio[0].size());
            const auto observation = observe(meter);
            const double expected = publishedTableToneLufs(hz, .5);
            const double error = std::abs(observation.shortTermLufs - expected);
            results.maximumAnchorErrorDb = std::max(results.maximumAnchorErrorDb, error);
            // The fixed 48 kHz table is an independent response anchor, not an
            // exact high-rate oracle. Bilinear frequency warping and the RLB
            // numerator gain differ slightly across these sample rates.
            check("published response anchor " + std::to_string(int(hz)) + " Hz" + suffix,
                  observation.shortTermValid && std::isfinite(observation.shortTermLufs) && error < .12);
        }
        LoudnessMeter mono, stereo, scaled;
        mono.prepare(rate); stereo.prepare(rate); scaled.prepare(rate);
        auto single = tone(rate, 3.2, 997., 1.);
        auto opposite = single; opposite[1] = single[0]; for (auto& value : opposite[1]) value = -value;
        auto half = single; for (auto& value : half[0]) value *= .5f;
        const auto original = opposite;
        feed(mono, single, 0, single[0].size()); feed(stereo, opposite, 0, opposite[0].size(), true);
        feed(scaled, half, 0, half[0].size());
        const auto a = observe(mono), b = observe(stereo), c = observe(scaled);
        check("997 Hz full-scale single front channel is -3.01 LKFS" + suffix,
              a.momentaryValid && a.shortTermValid && std::abs(a.momentaryLufs + 3.01) < .1 && std::abs(a.shortTermLufs + 3.01) < .1);
        check("opposite ears sum energy with +3.0103 dB" + suffix, b.shortTermValid
              && std::abs((b.shortTermLufs - a.shortTermLufs) - 10 * std::log10(2.)) < 1e-9
              && std::abs((b.momentaryLufs - a.momentaryLufs) - 10 * std::log10(2.)) < 1e-9);
        check("integrated energy preserves stereo and attenuation scales" + suffix,
              a.integratedValid && b.integratedValid && c.integratedValid
              && std::abs(b.integratedLufs - a.integratedLufs - 10 * std::log10(2.)) < 1e-8
              && std::abs(c.integratedLufs - a.integratedLufs + 20 * std::log10(2.)) < 1e-8);
        check("half amplitude shifts both windows -6.0206 dB" + suffix,
              std::abs((c.shortTermLufs - a.shortTermLufs) - 20 * std::log10(.5)) < 1e-9
              && std::abs((c.momentaryLufs - a.momentaryLufs) - 20 * std::log10(.5)) < 1e-9);
        check("meter preserves input PCM bit for bit" + suffix, sameBits(opposite, original));
        LoudnessMeter quietTone; quietTone.prepare(rate);
        const auto lowLevel = tone(rate, 3.2, 997., 1e-6);
        feed(quietTone, lowLevel, 0, lowLevel[0].size());
        const auto low = observe(quietTone);
        check("below absolute gate is integrated silence, not a false low programme" + suffix,
              low.integratedReady && low.integratedValid && low.integratedLufs == -std::numeric_limits<double>::infinity());
        check("ungated low-level tone remains valid at minus 120 dB" + suffix,
              low.momentaryValid && low.shortTermValid && std::isfinite(low.momentaryLufs) && std::isfinite(low.shortTermLufs)
              && std::abs(low.shortTermLufs - a.shortTermLufs + 120.) < 1e-6
              && std::abs(low.momentaryLufs - a.momentaryLufs + 120.) < 1e-6);
    }

    // Changing amplitudes, DC offsets, asymmetric ears, pulses and quiet gaps
    // distinguish rolling rectangular energy from EMA, gated or peak meters.
    auto pulses = silence(4800 * 45);
    for (std::size_t i = 0; i < pulses[0].size(); ++i) {
        const auto bin = i / 4800;
        const double gain = bin % 7 == 0 ? .8 : bin % 7 == 3 ? .04 : bin % 7 == 4 ? 0 : .2;
        pulses[0][i] = float(gain * std::sin(2 * pi * 997 * double(i) / 48000.) + (bin % 5 == 1 ? .1 : 0));
        pulses[1][i] = float(.7 * gain * std::cos(2 * pi * 113 * double(i) / 48000.));
        if (i % 17003 == 0) pulses[0][i] += 1.3f;
    }
    const auto reference = referenceEnergy(pulses);
    LoudnessMeter whole, segmented; whole.prepare(48000); segmented.prepare(48000);
    bool pulseMatches = true, segmentationMatches = true;
    for (std::size_t end = 4800; end <= pulses[0].size(); end += 4800) {
        feed(whole, pulses, end - 4800, end); feed(segmented, pulses, end - 4800, end, true);
        const auto a = observe(whole), b = observe(segmented);
        segmentationMatches = segmentationMatches && equal(a, b);
        if (a.momentaryReady) pulseMatches = pulseMatches && std::abs(a.momentaryLufs - referenceWindow(reference, end, 19200)) < 1e-6;
        if (a.shortTermReady) pulseMatches = pulseMatches && std::abs(a.shortTermLufs - referenceWindow(reference, end, 144000)) < 1e-6;
    }
    check("pulse/DC/asymmetric windows match independent per-frame rectangular oracle", pulseMatches);
    check("packet segmentation preserves every publication bit for bit", segmentationMatches);
    {
        // Independent per-frame filter oracle and two complete gating passes,
        // not production window/AVL helpers or a histogram approximation.
        std::vector<long double> blocks;
        constexpr std::size_t block = 19200, hop = 4800;
        const auto gate = std::pow(10.0L, (-70.0L + .691L) / 10.0L);
        long double sum = 0; std::size_t count = 0;
        for (std::size_t end = block; end <= reference.size(); end += hop) {
            long double energy = 0;
            for (std::size_t i = end - block; i < end; ++i) energy += reference[i];
            energy /= block;
            if (energy >= gate) { blocks.push_back(energy); sum += energy; ++count; }
        }
        const auto threshold = std::max(gate, count ? sum / count * .1L : gate);
        sum = 0; count = 0;
        for (const auto energy : blocks) if (energy >= threshold) { sum += energy; ++count; }
        const double expected = count ? double(-.691L + 10 * std::log10(sum / count))
                                      : -std::numeric_limits<double>::infinity();
        check("actual PCM integrated result matches independent two-pass gating oracle",
              observe(whole).integratedValid && std::abs(observe(whole).integratedLufs - expected) < 1e-6);
    }

    LoudnessMeter startupFault; startupFault.prepare(48000);
    auto firstFault = silence(4800 * 31); firstFault[0][4799] = std::numeric_limits<float>::quiet_NaN();
    feed(startupFault, firstFault, 0, 4800 * 3);
    check("startup contamination never supplies an early full window", !observe(startupFault).momentaryReady
          && !observe(startupFault).momentaryValid && !observe(startupFault).shortTermReady);
    feed(startupFault, firstFault, 4800 * 3, 4800 * 4);
    check("startup fault remains represented in first full momentary window", observe(startupFault).momentaryReady
          && !observe(startupFault).momentaryValid && !observe(startupFault).shortTermReady);
    feed(startupFault, firstFault, 4800 * 4, 4800 * 30);
    check("startup fault remains represented in first full short-term window", observe(startupFault).momentaryValid
          && observe(startupFault).shortTermReady && !observe(startupFault).shortTermValid);
    feed(startupFault, firstFault, 4800 * 30, 4800 * 31);
    check("startup fault rolls out after thirty clean subsequent bins", observe(startupFault).shortTermValid);
    check("integrated measurement cannot forget earlier invalid programme frames",
          observe(startupFault).integratedReady && !observe(startupFault).integratedValid);
    startupFault.reset(71);
    check("reset epoch is published with cleared history", observe(startupFault).resetGeneration == 71
          && observe(startupFault).frames == 0 && !observe(startupFault).integratedReady);
    const auto cleanReset = silence(19200); feed(startupFault, cleanReset, 0, 19200);
    check("new reset epoch can form a clean integrated result", observe(startupFault).resetGeneration == 71
          && observe(startupFault).integratedValid && std::isinf(observe(startupFault).integratedLufs));

    for (const float fault : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity()}) {
        LoudnessMeter meter; meter.prepare(48000);
        auto quiet = silence(4800 * 61); quiet[1][4800 * 30] = fault;
        const auto untouched = quiet;
        feed(meter, quiet, 0, 4800 * 30);
        const auto before = observe(meter);
        feed(meter, quiet, 4800 * 30, 4800 * 30 + 1);
        check("nonfinite sample changes no publication before exact tick", equal(before, observe(meter)));
        feed(meter, quiet, 4800 * 30 + 1, 4800 * 31);
        auto bad = observe(meter);
        check("fault bin keeps full-window readiness but invalidates both values", bad.momentaryReady && bad.shortTermReady
              && !bad.momentaryValid && !bad.shortTermValid && std::isnan(bad.momentaryLufs) && std::isnan(bad.shortTermLufs));
        feed(meter, quiet, 4800 * 31, 4800 * 34);
        check("fault remains in momentary for four bins", !observe(meter).momentaryValid);
        feed(meter, quiet, 4800 * 34, 4800 * 35);
        bad = observe(meter);
        check("momentary recovers when contaminated bin rolls out", bad.momentaryValid && !bad.shortTermValid
              && bad.momentaryLufs == -std::numeric_limits<double>::infinity());
        feed(meter, quiet, 4800 * 35, 4800 * 60);
        check("fault remains in short term for thirty bins", !observe(meter).shortTermValid);
        feed(meter, quiet, 4800 * 60, 4800 * 61);
        bad = observe(meter);
        check("short term recovers when contaminated bin rolls out", bad.shortTermValid
              && bad.shortTermLufs == -std::numeric_limits<double>::infinity() && sameBits(quiet, untouched));
        meter.reset(); feed(meter, quiet, 0, 4800 * 4);
        check("owner reset removes past contamination and requires fresh window", observe(meter).momentaryValid && !observe(meter).shortTermReady);
    }
    LoudnessMeter filterReset, cleanFilter; filterReset.prepare(48000); cleanFilter.prepare(48000);
    const auto warm = tone(48000, .3, 20, .8, .3);
    feed(filterReset, warm, 0, warm[0].size());
    float fault = std::numeric_limits<float>::quiet_NaN(), zero = 0;
    filterReset.process(&fault, &zero, 1);
    const auto tail = tone(48000, 3.1, 997, .2, .7);
    feed(filterReset, tail, 0, tail[0].size());
    cleanFilter.process(&zero, &zero, 1); feed(cleanFilter, tail, 0, tail[0].size());
    check("nonfinite resets filter history while preserving fault-bin invalidity", observe(filterReset).shortTermValid
          && std::abs(observe(filterReset).shortTermLufs - observe(cleanFilter).shortTermLufs) < .0001);
    // A reset after real filter history must equal a newly prepared meter.
    whole.reset(); LoudnessMeter newlyPrepared; newlyPrepared.prepare(48000);
    feed(whole, pulses, 0, 4800 * 30, true); feed(newlyPrepared, pulses, 0, 4800 * 30, true);
    const auto reset = observe(whole), brandNew = observe(newlyPrepared);
    check("reset clears both ears and both filter stages", reset.frames == brandNew.frames
          && reset.momentaryLufs == brandNew.momentaryLufs && reset.shortTermLufs == brandNew.shortTermLufs);
    check("failed preparation clears an already-ready meter", !whole.prepare(44101) && !whole.prepared()
          && observe(whole).frames == 0 && !observe(whole).momentaryReady && !observe(whole).shortTermReady);

    // One writer and one independent reader. Atomic payload must remain
    // coherent, with no invalid combinations at startup or at a ready tick.
    LoudnessMeter concurrent; concurrent.prepare(48000);
    const auto concurrentTone = tone(48000, .1, 1000, .4, -1);
    std::atomic<bool> done{false}; std::atomic<unsigned> successfulReads{0};
    bool coherent = true;
    std::thread reader([&] {
        uint64_t previousFrames = 0;
        while (!done.load()) {
            LoudnessObservation value;
            if (!concurrent.read(value)) continue;
            ++successfulReads;
            coherent = coherent && !(value.publication & 1u) && value.frames % 4800 == 0 && value.frames >= previousFrames
                && value.momentaryReady == (value.frames >= 19200) && value.shortTermReady == (value.frames >= 144000)
                && value.momentaryValid == value.momentaryReady && value.shortTermValid == value.shortTermReady
                && (!value.momentaryValid || std::isfinite(value.momentaryLufs))
                && (!value.shortTermValid || std::isfinite(value.shortTermLufs));
            previousFrames = value.frames;
        }
    });
    for (int bin = 0; bin < 350; ++bin) {
        feed(concurrent, concurrentTone, 0, concurrentTone[0].size());
        if (bin % 10 == 0) std::this_thread::yield();
    }
    done.store(true); reader.join();
    check("bounded atomic reader observes coherent concurrent ticks", coherent && successfulReads.load() > 0);
    return results;
}
}
#ifndef AURA_LOUDNESS_TEST_STANDALONE
juce::var runLoudnessMeterTests() {
    const auto results = runPortableLoudnessTests();
    juce::Array<juce::var> cases;
    for (const auto& test : results.cases) {
        auto* item = new juce::DynamicObject(); item->setProperty("name", juce::String(test.name));
        item->setProperty("passed", test.passed); cases.add(juce::var(item));
    }
    auto* result = new juce::DynamicObject(); result->setProperty("count", int(results.cases.size()));
    result->setProperty("failed", results.failed); result->setProperty("cases", juce::var(cases));
    result->setProperty("maximumAnchorErrorDb", results.maximumAnchorErrorDb);
    result->setProperty("claimLimit", "Portable stereo M/S and gated integrated numerical tests; no LRA, EBU certification, hardware route or realtime deadline qualification.");
    return juce::var(result);
}
#endif
}
#ifdef AURA_LOUDNESS_TEST_STANDALONE
int main() {
    const auto results = aura::runPortableLoudnessTests();
    for (const auto& test : results.cases) if (!test.passed) std::cout << "FAIL: " << test.name << '\n';
    std::cout << "count=" << results.cases.size() << " failed=" << results.failed
              << " maximumAnchorErrorDb=" << results.maximumAnchorErrorDb << '\n';
    return results.failed == 0 ? 0 : 1;
}
#endif
