#include "audio/CrossfeedProcessor.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <limits>

namespace aura
{
namespace
{
using Audio = juce::AudioBuffer<float>;
using Crossfeed = CrossfeedProcessor;
constexpr double pi = juce::MathConstants<double>::pi;
Audio inputAudio(int frames)
{
    Audio audio(2, frames);
    std::uint32_t random = 0x21837a4u;
    for (int n = 0; n < frames; ++n)
        for (int ch = 0; ch < 2; ++ch)
        {
            random = random * 1664525u + 1013904223u;
            audio.setSample(ch, n, float(double(random) / 4294967296. - .5));
        }
    return audio;
}
double error(const Audio &a, const Audio &b)
{
    double result = 0;
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < a.getNumSamples(); ++n)
            result = std::max(result, std::abs(double(a.getSample(ch, n)) - b.getSample(ch, n)));
    return result;
}
void run(Crossfeed &processor, Audio &audio, bool varied = true)
{
    juce::MidiBuffer midi;
    const std::array<int, 7> sizes{1, 17, 256, 3, 509, 127, 41};
    int start = 0, turn = 0;
    while (start < audio.getNumSamples())
    {
        const int count = std::min(audio.getNumSamples() - start,
            varied ? sizes[std::size_t(turn++) % sizes.size()] : audio.getNumSamples());
        Audio view(audio.getArrayOfWritePointers(), 2, start, count);
        processor.processBlock(view, midi); start += count;
    }
}
void configure(Crossfeed &processor)
{
    processor.setParameterPlain("feed", 27.13f); processor.setParameterPlain("cutoffHz", 923);
    processor.setParameterPlain("delayMs", .357f); processor.setParameterPlain("trimDb", -3.21f);
}
void writeFloat(std::uint8_t *bytes, float value)
{
    const auto bits = std::bit_cast<std::uint32_t>(value);
    for (int n = 0; n < 4; ++n) bytes[n] = std::uint8_t(bits >> (8 * n));
}
// Independent closed-form impulse, with no state recurrence or kernel helper.
double crossedImpulse(const CrossfeedSettings &s, double rate, int n)
{
    const double tangent = std::tan(pi * s.cutoffHz / rate);
    const double decay = (1 - tangent) / (1 + tangent);
    const double delay = double(s.delayMs) * rate / 1000.;
    const int whole = int(std::floor(delay)); const double fraction = delay - whole;
    const auto impulse = [=](int time)
    {
        if (time < 0) return 0.;
        const double first = tangent / (1 + tangent);
        return time == 0 ? first : first * (1 + decay) * std::pow(decay, time - 1);
    };
    return double(s.feed) / 100. * std::pow(10., double(s.trimDb) / 20.)
        * ((1 - fraction) * impulse(n - whole) + fraction * impulse(n - whole - 1));
}
std::complex<double> analyticCross(const CrossfeedSettings &s, double rate, double hz)
{
    const double w = 2 * pi * hz / rate;
    const auto analog = 1. / std::complex<double>(1, std::tan(w * .5) / std::tan(pi * s.cutoffHz / rate));
    const double samples = double(s.delayMs) * rate / 1000., whole = std::floor(samples), fraction = samples - whole;
    const auto delayed = (1 - fraction) * std::polar(1., -w * whole)
                       + fraction * std::polar(1., -w * (whole + 1));
    return analog * delayed * (double(s.feed) / 100. * std::pow(10., double(s.trimDb) / 20.));
}
}
juce::var runCrossfeedTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String &name, bool passed, double metric = 0, double limit = 0)
    {
        auto *item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("metric", metric); item->setProperty("limit", limit); cases.add(juce::var(item));
        if (!passed) ++failed;
    };
    for (double rate : {8000., 44100., 48000., 88200., 96000., 176400., 192000., 384000.})
    {
        const auto label = juce::String(int(rate));
        Crossfeed neutral; neutral.prepareToPlay(rate, 128);
        Audio source = inputAudio(4099), dry(source); run(neutral, dry);
        check("Feed zero exact finite pass at " + label, neutral.isPrepared() && error(source, dry) == 0
            && neutral.getLatencySamples() == 0 && neutral.preparedSampleRate() == rate, error(source, dry), 0);
        Crossfeed varied, whole; configure(varied); configure(whole);
        varied.prepareToPlay(rate, 1); whole.prepareToPlay(rate, 4099);
        Audio a(source), b(source); run(varied, a); run(whole, b, false);
        check("Variable callback partition equality at " + label, error(a, b) == 0, error(a, b), 0);
        varied.reset(); whole.reset(); varied.setParameterPlain("feed", 40); whole.setParameterPlain("feed", 40);
        varied.setParameterPlain("delayMs", 1); whole.setParameterPlain("delayMs", 1);
        varied.setParameterPlain("cutoffHz", 200); whole.setParameterPlain("cutoffHz", 200);
        varied.setParameterPlain("trimDb", -12); whole.setParameterPlain("trimDb", -12);
        Audio transitionA(source), transitionB(source); run(varied, transitionA); run(whole, transitionB, false);
        check("Smoothing callback partition equality at " + label, error(transitionA, transitionB) == 0,
            error(transitionA, transitionB), 0);
        configure(varied); configure(whole); varied.reset(); whole.reset();
        varied.reset(); Audio reset(source); run(varied, reset);
        check("Reset reproduces PCM and preserves target at " + label, error(reset, b) == 0, error(reset, b), 0);

        const auto s = whole.settings(); CrossfeedKernel core; core.prepare(s, rate);
        Audio kernelAudio(source); core.process(kernelAudio.getWritePointer(0), kernelAudio.getWritePointer(1), 4099);
        check("Portable kernel and adapter PCM agree at " + label, error(kernelAudio, b) == 0, error(kernelAudio, b), 0);
        Audio impulse(2, 4099); impulse.clear(); impulse.setSample(0, 0, .5f); whole.reset(); run(whole, impulse);
        double impulseError = 0;
        for (int n = 0; n < impulse.getNumSamples(); ++n)
        {
            impulseError = std::max(impulseError, std::abs(double(impulse.getSample(1, n)) - .5 * crossedImpulse(s, rate, n)));
            const double direct = n == 0 ? .5 * (1 - double(s.feed) / 100.) * std::pow(10., double(s.trimDb) / 20.) : 0;
            impulseError = std::max(impulseError, std::abs(double(impulse.getSample(0, n)) - direct));
        }
        check("Independent fractional-delay impulse and zero direct latency at " + label,
            impulseError < 3e-8, impulseError, 3e-8);
        double responseError = 0;
        for (double hz : {0., 200., 923., 1800., rate * .4})
            responseError = std::max(responseError, std::abs(CrossfeedKernel::crossResponse(s, rate, hz) - analyticCross(s, rate, hz)));
        check("Independent prewarped analog target transfer at " + label, responseError < 1e-12, responseError, 1e-12);
        // Measured complex transfer of one channel into the other; discard the
        // first half so filter/delay startup cannot masquerade as a response.
        const double hz = 997, w = 2 * pi * hz / rate;
        const int frames = int(rate / 2); Audio tone(2, frames); tone.clear();
        for (int n = 0; n < frames; ++n) tone.setSample(0, n, float(.2 * std::cos(w * n)));
        whole.reset(); run(whole, tone);
        // Fit sin/cos by two-column least squares rather than assuming a whole
        // number of cycles in the retained window.
        double cc = 0, ss = 0, cs = 0, yc = 0, ys = 0;
        for (int n = frames / 2; n < frames; ++n)
        {
            const double c = std::cos(w * n), sin = std::sin(w * n), y = tone.getSample(1, n);
            cc += c * c; ss += sin * sin; cs += c * sin; yc += y * c; ys += y * sin;
        }
        const double determinant = cc * ss - cs * cs;
        const std::complex<double> measured{(yc * ss - ys * cs) / determinant / .2,
                                          -(ys * cc - yc * cs) / determinant / .2};
        const double toneError = std::abs(measured - analyticCross(s, rate, hz));
        check("Actual opposite-channel complex tone transfer at " + label, toneError < 2e-7, toneError, 2e-7);
        Crossfeed unity; unity.setParameterPlain("feed", 40); unity.setParameterPlain("cutoffHz", 200);
        unity.setParameterPlain("delayMs", 1); unity.prepareToPlay(rate, 256);
        Audio dc(2, int(rate / 4));
        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < dc.getNumSamples(); ++n) dc.setSample(ch, n, .25f);
        run(unity, dc); const double dcError = std::abs(double(dc.getSample(0, dc.getNumSamples() - 1)) - .25);
        check("Mono DC steady unity at max feed/delay at " + label, dcError < 1e-7, dcError, 1e-7);
    }
    Crossfeed swapA, swapB; configure(swapA); configure(swapB);
    swapA.prepareToPlay(48000, 128); swapB.prepareToPlay(48000, 128);
    Audio original = inputAudio(4001), swapped(original);
    for (int n = 0; n < original.getNumSamples(); ++n)
    { swapped.setSample(0, n, original.getSample(1, n)); swapped.setSample(1, n, original.getSample(0, n)); }
    run(swapA, original); run(swapB, swapped);
    double swapError = 0;
    for (int n = 0; n < original.getNumSamples(); ++n)
        for (int ch = 0; ch < 2; ++ch)
            swapError = std::max(swapError, std::abs(double(original.getSample(ch, n)) - swapped.getSample(1 - ch, n)));
    check("Stereo exchange symmetry", swapError == 0, swapError, 0);

    juce::MidiBuffer midi; Crossfeed ramp; ramp.prepareToPlay(48000, 16); ramp.setParameterPlain("trimDb", -12);
    Audio rampAudio(2, 1060);
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 1060; ++n) rampAudio.setSample(ch, n, .5f);
    run(ramp, rampAudio); double rampError = 0;
    for (int n = 0; n < 1060; ++n)
    {
        const double fraction = std::min(1., double(n + 1) / 960.);
        const double expected = .5 * (1 + fraction * (std::pow(10., -12. / 20.) - 1));
        rampError = std::max(rampError, std::abs(double(rampAudio.getSample(0, n)) - expected));
    }
    check("Trim gain reaches target over 20 ms", rampError < 3e-8, rampError, 3e-8);
    Crossfeed tiny; tiny.prepareToPlay(48000, 1); Audio tinyAudio(2, 12);
    const std::array<std::uint32_t, 12> tinyBits{0, 0x80000000u, 1, 0x80000001u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0xff7fffffu};
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 12; ++n)
        tinyAudio.setSample(ch, n, std::bit_cast<float>(tinyBits[std::size_t(n)]));
    tiny.processBlock(tinyAudio, midi); bool bitExact = true;
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 12; ++n)
        bitExact = bitExact && std::bit_cast<std::uint32_t>(tinyAudio.getSample(ch, n)) == tinyBits[std::size_t(n)];
    check("Unity preserves finite float bits including signed zero/subnormals under FTZ/DAZ", bitExact);
    tiny.setParameterPlain("cutoffHz", 2000); tiny.setParameterPlain("delayMs", 1);
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 12; ++n)
        tinyAudio.setSample(ch, n, std::bit_cast<float>(tinyBits[std::size_t(n)]));
    tiny.processBlock(tinyAudio, midi); bitExact = true;
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 12; ++n)
        bitExact = bitExact && std::bit_cast<std::uint32_t>(tinyAudio.getSample(ch, n)) == tinyBits[std::size_t(n)];
    check("Hidden cutoff/delay smoothing preserves finite unity float bits", bitExact);
    for (float delay : {0.f, 1.f})
    {
        Crossfeed edge; edge.setParameterPlain("feed", 40); edge.setParameterPlain("delayMs", delay);
        edge.prepareToPlay(384000, 1); Audio impulse(2, 4099); impulse.clear(); impulse.setSample(0, 0, .5f); run(edge, impulse);
        double maximum = 0;
        for (int n = 0; n < 4099; ++n) maximum = std::max(maximum,
            std::abs(double(impulse.getSample(1, n)) - .5 * crossedImpulse(edge.settings(), 384000, n)));
        check("Zero/max delay ring boundary impulse " + juce::String(delay), maximum < 1e-8, maximum, 1e-8);
    }
    Crossfeed aliased, reference; configure(aliased); configure(reference);
    aliased.prepareToPlay(48000, 128); reference.prepareToPlay(48000, 128);
    Audio mono(1, 3001), duplicated(2, 3001);
    for (int n = 0; n < 3001; ++n)
    {
        const float x = float(.3 * std::sin(.171 * n)); mono.setSample(0, n, x);
        duplicated.setSample(0, n, x); duplicated.setSample(1, n, x);
    }
    std::array<float *, 2> shared{mono.getWritePointer(0), mono.getWritePointer(0)};
    Audio sharedView(shared.data(), 2, mono.getNumSamples()); aliased.processBlock(sharedView, midi); run(reference, duplicated);
    double aliasError = 0;
    for (int n = 0; n < 3001; ++n) aliasError = std::max(aliasError,
        std::abs(double(mono.getSample(0, n)) - duplicated.getSample(0, n)));
    check("Aliased stereo reads precede both writes", aliasError == 0, aliasError, 0);
    Crossfeed moving; moving.prepareToPlay(384000, 17); Audio block(2, 127); bool bounded = true; double peak = 0;
    for (int turn = 0; turn < 1000; ++turn)
    {
        moving.setParameterPlain("feed", turn % 2 ? 0.f : 40.f); moving.setParameterPlain("cutoffHz", turn % 2 ? 200.f : 2000.f);
        moving.setParameterPlain("delayMs", turn % 2 ? 0.f : 1.f); moving.setParameterPlain("trimDb", turn % 2 ? 0.f : -12.f);
        for (int n = 0; n < 127; ++n)
        { block.setSample(0, n, float(.5 * std::sin(.137 * (turn * 127 + n)))); block.setSample(1, n, n % 2 ? -.5f : .5f); }
        moving.processBlock(block, midi);
        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 127; ++n)
        { const double y = block.getSample(ch, n); bounded = bounded && std::isfinite(y) && std::abs(y) <= .500001; peak = std::max(peak, std::abs(y)); }
    }
    check("Rapid extreme retarget observations stay finite and bounded", bounded, peak, .500001);

    Crossfeed producer, consumer; configure(producer); juce::MemoryBlock saved;
    producer.getStateInformation(saved);
    std::array<std::uint8_t, 20> golden{}; golden[0] = 'X'; golden[1] = 'F'; golden[2] = 'D'; golden[3] = '1';
    const std::array<float, 4> fields{27.13f, 923, .357f, -3.21f};
    check("Desktop targets use exact XFD1 canonical control representation",
        producer.settings() == CrossfeedSettings{fields[0], fields[1], fields[2], fields[3]});
    for (std::size_t n = 0; n < fields.size(); ++n) writeFloat(golden.data() + 4 + 4 * n, fields[n]);
    const juce::MemoryBlock goldenState(golden.data(), golden.size());
    check("XFD1 independent strict 20-byte LE capture", producer.stateSaveSucceeded() && saved == goldenState, double(saved.getSize()), 20);
    consumer.setStateInformation(golden.data(), 20);
    check("Complete independent state decode", consumer.stateWasAccepted() && consumer.settings() == producer.settings());
    bool stable = true;
    for (int n = 0; n < 10; ++n)
    {
        consumer.setStateInformation(saved.getData(), int(saved.getSize())); consumer.getStateInformation(saved);
        stable = stable && consumer.stateWasAccepted() && consumer.stateSaveSucceeded() && saved == goldenState;
    }
    check("Ten save/restore cycles keep canonical bytes stable", stable);
    const auto reject = [&](const juce::String &name, const void *data, int size)
    {
        const auto before = consumer.settings(); consumer.setStateInformation(data, size);
        check(name, !consumer.stateWasAccepted() && consumer.settings() == before);
    };
    reject("Null state rejects atomically", nullptr, 20); reject("Empty state rejects", nullptr, 0);
    reject("Truncated state rejects", golden.data(), 19); reject("Extra state bytes reject", golden.data(), 21);
    auto bad = golden; bad[3] = '2'; reject("Future state version rejects", bad.data(), 20);
    for (std::size_t n = 0; n < fields.size(); ++n)
        for (float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -100.f, 100000.f})
        { bad = golden; writeFloat(bad.data() + 4 + 4 * n, value); reject("Invalid state field " + juce::String(int(n)), bad.data(), 20); }
    CrossfeedKernel portable; CrossfeedSettings restored;
    check("Desktop state accepted by portable decoder", CrossfeedKernel::decodeState(saved.getData(), saved.getSize(), restored)
          && restored == producer.settings());
    const auto before = restored;
    check("Portable invalid decoder preserves destination", !CrossfeedKernel::decodeState(bad.data(), 20, restored) && restored == before);
    producer.prepareToPlay(48000, 256); consumer.setStateInformation(golden.data(), 20); consumer.prepareToPlay(48000, 256);
    Audio recall = inputAudio(2003), first(recall), second(recall); run(producer, first); run(consumer, second);
    check("State restoration reproduces PCM", error(first, second) == 0, error(first, second), 0);
    Audio portableRecall(recall); portable.prepare(restored, 48000);
    portable.process(portableRecall.getWritePointer(0), portableRecall.getWritePointer(1), 2003);
    check("Portable decoded state reproduces desktop PCM exactly", error(first, portableRecall) == 0,
        error(first, portableRecall), 0);
    auto *control = dynamic_cast<juce::AudioParameterFloat *>(producer.getParameters()[0]);
    if (control) control->setValueNotifyingHost(std::numeric_limits<float>::quiet_NaN());
    producer.getStateInformation(saved);
    check("Invalid parameter capture empties stale bytes and reports failure", control && !producer.stateSaveSucceeded() && saved.getSize() == 0);
    check("Four controls with strict plain ranges", consumer.getParameters().size() == 4 && !consumer.setParameterPlain("unknown", 0)
        && !consumer.setParameterPlain("feed", 40.01f) && !consumer.setParameterPlain("cutoffHz", 199)
        && !consumer.setParameterPlain("delayMs", 1.001f) && !consumer.setParameterPlain("trimDb", .01f)
        && !consumer.setParameterPlain("feed", std::numeric_limits<float>::quiet_NaN()));

    Crossfeed fault; configure(fault); fault.prepareToPlay(48000, 256);
    Audio warm = inputAudio(113); run(fault, warm); Audio faults(2, 700); faults.clear();
    faults.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
    faults.setSample(1, 0, std::numeric_limits<float>::infinity()); fault.processBlock(faults, midi);
    check("Nonfinite inputs clear both contaminated filter/delay histories", faults.getMagnitude(0, 700) == 0);
    bool ratesRejected = true;
    for (double rate : {0., 7999., 384001., std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
    {
        Crossfeed invalid; invalid.prepareToPlay(rate, 256); Audio audio = inputAudio(97); invalid.processBlock(audio, midi);
        ratesRejected = ratesRejected && !invalid.isPrepared() && audio.getMagnitude(0, 97) == 0;
    }
    check("Invalid rates refuse preparation and clear output", ratesRejected);
    Crossfeed stopped; Audio audio = inputAudio(97); stopped.processBlock(audio, midi);
    check("Unprepared processor clears output", audio.getMagnitude(0, 97) == 0);
    stopped.prepareToPlay(48000, 0); check("Zero prepare frame size refuses preparation", !stopped.isPrepared());
    stopped.prepareToPlay(48000, 256); stopped.releaseResources(); audio = inputAudio(97); stopped.processBlock(audio, midi);
    check("Release clears output and prepared rate", !stopped.isPrepared() && stopped.preparedSampleRate() == 0 && audio.getMagnitude(0, 97) == 0);
    check("IIR history not advertised as finite", !std::isfinite(stopped.getTailLengthSeconds()));
    check("Invalid target response arguments yield NaN", std::isnan(CrossfeedKernel::crossMagnitude({}, 0, 1000))
        && std::isnan(CrossfeedKernel::crossMagnitude({}, 48000, 24001)));
    // Zero feed must still advance history: turning it on after warmup gets an
    // established DC cross path throughout the feed ramp.
    CrossfeedKernel history; history.prepare({}, 48000);
    for (int n = 0; n < 10000; ++n) history.tick(1, 0);
    CrossfeedSettings fed; fed.feed = 40; history.setSettings(fed); const auto early = history.tick(1, 0);
    check("Zero-feed history continues advancing", std::abs(early[1] - .4 / 960.) < 1e-10,
        std::abs(early[1] - .4 / 960.), 1e-10);
    auto *result = new juce::DynamicObject(); result->setProperty("failed", failed); result->setProperty("count", cases.size());
    result->setProperty("cases", juce::var(cases));
    result->setProperty("claimLimit", "Synthetic offline direct/cross transfer, fractional-delay, state and bounded transition checks only. "
        "No perceptual benefit, artifact-free delay modulation, hardware, installation or realtime deadline claims.");
    return juce::var(result);
}
} // namespace aura
