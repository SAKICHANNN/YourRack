#include "audio/ChannelAlignmentProcessor.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace aura
{
namespace
{
using Audio = juce::AudioBuffer<float>;
using Calibration = ChannelAlignmentProcessor;
Audio sourceAudio(int frames)
{
    Audio b(2, frames); std::uint32_t random = 0x82ac019u;
    for (int n = 0; n < frames; ++n) for (int ch = 0; ch < 2; ++ch)
    { random = random * 1664525u + 1013904223u; b.setSample(ch, n, float(double(random) / 4294967296. - .5)); }
    return b;
}
double error(const Audio &a, const Audio &b)
{
    double result = 0;
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < a.getNumSamples(); ++n)
        result = std::max(result, std::abs(double(a.getSample(ch, n)) - b.getSample(ch, n)));
    return result;
}
void run(Calibration &p, Audio &b, bool varied = true)
{
    juce::MidiBuffer midi; const std::array<int, 6> sizes{1, 17, 509, 3, 127, 256};
    int start = 0, turn = 0;
    while (start < b.getNumSamples())
    {
        const int count = std::min(b.getNumSamples() - start,
            varied ? sizes[std::size_t(turn++) % sizes.size()] : b.getNumSamples());
        Audio view(b.getArrayOfWritePointers(), 2, start, count); p.processBlock(view, midi); start += count;
    }
}
void configure(Calibration &p)
{
    p.setParameterPlain("leftGainDb", -3.21f); p.setParameterPlain("rightGainDb", 2.13f);
    p.setParameterPlain("leftDelayMs", 1.137f); p.setParameterPlain("rightDelayMs", 20);
    p.setParameterPlain("rightInvert", 1);
}
void writeFloat(std::uint8_t *b, float v)
{
    const auto bits = std::bit_cast<std::uint32_t>(v);
    for (int n = 0; n < 4; ++n) b[n] = std::uint8_t(bits >> (8 * n));
}
}
juce::var runChannelAlignmentTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String &name, bool passed, double metric = 0, double limit = 0)
    {
        auto *item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("metric", metric); item->setProperty("limit", limit); cases.add(juce::var(item));
        if (!passed) ++failed;
    };
    for(bool precise : {false,true})
    {
        Calibration processor(precise);juce::MidiBuffer midi;Audio data(2,256);
        check("Unprepared channel meter is unavailable",processor.outputSamplePeak(0)<0 && processor.outputSamplePeak(1)<0);
        processor.prepareToPlay(48000,256);processor.setParameterPlain("leftGainDb",-6);
        for(int block=0;block<8;++block)
        {
            for(int n=0;n<256;++n){data.setSample(0,n,.4f);data.setSample(1,n,-.1f);}
            processor.processBlock(data,midi);
        }
        check(juce::String(precise?"Fractional":"Integer")+" meter matches each actual post-gain PCM channel separately",
            processor.outputSamplePeak(0)==data.getMagnitude(0,0,256) && processor.outputSamplePeak(1)==data.getMagnitude(1,0,256)
            && processor.outputSamplePeak(0)>processor.outputSamplePeak(1) && processor.outputSamplePeak(2)<0);
        juce::Thread::sleep(370);
        check("Stalled processor meter expires without a new publication",processor.outputSamplePeak(0)<0 && processor.outputSamplePeak(1)<0);
        data.clear();processor.processBlock(data,midi);
        check("Resumed silent processing publishes valid zero peaks",processor.outputSamplePeak(0)>=0 && processor.outputSamplePeak(1)>=0);
        processor.reset();check("Reset discards meter data immediately",processor.outputSamplePeak(0)<0);
        processor.releaseResources();check("Release discards meter data immediately",processor.outputSamplePeak(1)<0);
    }
    // Include the two whole-chain 4x internal rates: the full 20 ms tap must
    // remain causal and distinct from the write position at 352.8/384 kHz.
    for (double rate : {44100., 48000., 88200., 96000., 176400., 192000., 352800., 384000.})
    {
        const auto label = juce::String(int(rate)); Audio source = sourceAudio(8003), dry(source);
        Calibration neutral; neutral.prepareToPlay(rate, 1); run(neutral, dry);
        check("Exact neutral PCM and zero PDC at " + label, neutral.isPrepared() && error(source, dry) == 0
            && neutral.getLatencySamples() == 0 && neutral.preparedSampleRate() == rate);
        Calibration varied, whole; configure(varied); configure(whole);
        varied.prepareToPlay(rate, 1); whole.prepareToPlay(rate, 8003);
        Audio a(source), b(source); run(varied, a); run(whole, b, false);
        check("Stable callback partition equality at " + label, error(a, b) == 0, error(a, b), 0);
        const auto s = whole.settings(); Audio impulse(2, 8003); impulse.clear();
        impulse.setSample(0, 0, .5f); impulse.setSample(1, 7, -.25f); whole.reset(); run(whole, impulse);
        // Independently compute the causal integer impulses; no helper/kernel oracle.
        const int ld = int(std::round(double(s.leftDelayMs) * rate / 1000.));
        const int rd = int(std::round(double(s.rightDelayMs) * rate / 1000.));
        double impulseError = 0;
        for (int n = 0; n < 8003; ++n)
        {
            const double l = n == ld ? .5 * std::pow(10., double(s.leftGainDb) / 20.) : 0;
            const double r = n == rd + 7 ? .25 * std::pow(10., double(s.rightGainDb) / 20.) : 0;
            impulseError = std::max({impulseError, std::abs(double(impulse.getSample(0, n)) - l),
                std::abs(double(impulse.getSample(1, n)) - r)});
        }
        check("Independent left/right delay, gain and polarity impulse at " + label, impulseError < 3e-8, impulseError, 3e-8);
        varied.reset(); whole.reset(); varied.setParameterPlain("leftGainDb", 6); whole.setParameterPlain("leftGainDb", 6);
        varied.setParameterPlain("leftDelayMs", 20); whole.setParameterPlain("leftDelayMs", 20);
        varied.setParameterPlain("rightInvert", 0); whole.setParameterPlain("rightInvert", 0);
        Audio transitionA(source), transitionB(source); run(varied, transitionA); run(whole, transitionB, false);
        check("Gain/polarity and delay transitions partition equality at " + label,
            error(transitionA, transitionB) == 0, error(transitionA, transitionB), 0);
        configure(varied); varied.reset(); Audio reset(source); run(varied, reset);
        check("Reset deterministically restores targets and empties history at " + label, error(reset, b) == 0);
        ChannelAlignmentKernel core; core.prepare(s, rate); Audio portable(source);
        core.process(portable.getWritePointer(0), portable.getWritePointer(1), std::size_t(portable.getNumSamples()));
        check("Portable kernel and JUCE adapter PCM agree at " + label, error(portable, b) == 0);
    }
    // Bit comparisons include signed zeros and subnormals under the adapter's FTZ/DAZ guard.
    const std::array<std::uint32_t, 12> bits{0, 0x80000000u, 1, 0x80000001u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0xff7fffffu};
    for (int delay : {0, 48, 960})
    {
        Calibration exact; exact.setParameterPlain("leftDelayMs", float(delay) / 48.f);
        exact.setParameterPlain("rightDelayMs", float(delay) / 48.f); exact.prepareToPlay(48000, 1);
        Audio b(2, 2100); b.clear();
        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 12; ++n) b.setSample(ch, n, std::bit_cast<float>(bits[std::size_t(n)]));
        run(exact, b); bool exactBits = true;
        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 2100; ++n)
        {
            const auto expected = n >= delay && n < delay + 12 ? bits[std::size_t(n - delay)] : 0u;
            exactBits = exactBits && std::bit_cast<std::uint32_t>(b.getSample(ch, n)) == expected;
        }
        check("Unity integer tap preserves float bits at delay " + juce::String(delay), exactBits);
    }
    Calibration ramp; ramp.prepareToPlay(48000, 1); ramp.setParameterPlain("leftGainDb", -24);
    ramp.setParameterPlain("rightInvert", 1); Audio constant(2, 1100);
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 1100; ++n) constant.setSample(ch, n, .5f);
    run(ramp, constant); double rampError = 0;
    for (int n = 0; n < 1100; ++n)
    {
        const double t = std::min(1., double(n + 1) / 960.);
        rampError = std::max({rampError, std::abs(double(constant.getSample(0, n)) - .5 * (1 + t * (std::pow(10., -24. / 20.) - 1))),
            std::abs(double(constant.getSample(1, n)) - .5 * (1 - 2 * t))});
    }
    check("Signed gain ramps for 20 ms without callback restarts", rampError < 3e-8, rampError, 3e-8);
    // Independent dual-tap oracle across a retarget in the middle of a fade.
    Calibration moving; moving.prepareToPlay(48000, 1); Audio tone(2, 3100);
    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 3100; ++n) tone.setSample(ch, n, float(.25 * std::sin(.031 * n)));
    const Audio original(tone); juce::MidiBuffer midi;
    Audio warm(tone.getArrayOfWritePointers(), 2, 0, 1000); moving.processBlock(warm, midi);
    moving.setParameterPlain("leftDelayMs", 1); Audio first(tone.getArrayOfWritePointers(), 2, 1000, 120); moving.processBlock(first, midi);
    moving.setParameterPlain("leftDelayMs", 2); Audio rest(tone.getArrayOfWritePointers(), 2, 1120, 1980); run(moving, rest);
    double fadeError = 0, delta = 0; bool bounded = true;
    for (int n = 1000; n < 3100; ++n)
    {
        const int elapsed = n - 1000; const int a = elapsed < 960 ? 0 : 48, b = elapsed < 960 ? 48 : 96;
        const double t = std::min(1., double(elapsed < 960 ? elapsed + 1 : elapsed - 960 + 1) / 960.);
        const double expected = (1 - t) * original.getSample(0, n - a) + t * original.getSample(0, n - b);
        const double output = tone.getSample(0, n);
        fadeError = std::max(fadeError, std::abs(output - expected));
        delta = std::max(delta, std::abs(output - tone.getSample(0, n - 1)));
        bounded = bounded && std::isfinite(output) && std::abs(output) <= .250001;
    }
    check("Mid-fade latest request queues until complete with exact dual-tap oracle", fadeError < 3e-8, fadeError, 3e-8);
    check("Observed sine delay transition is bounded and continuous", bounded && delta < .009, delta, .009);

    Calibration producer, consumer; configure(producer); juce::MemoryBlock saved; producer.getStateInformation(saved);
    std::array<std::uint8_t, 32> golden{}; golden[0] = 'C'; golden[1] = 'H'; golden[2] = 'N'; golden[3] = '1';
    const std::array<float, 4> fields{-3.21f, 2.13f, 1.137f, 20};
    for (std::size_t n = 0; n < fields.size(); ++n) writeFloat(golden.data() + 4 + 4 * n, fields[n]); golden[21] = 1;
    const juce::MemoryBlock goldenState(golden.data(), golden.size());
    check("Independent 32-byte CHN1 little-endian golden capture", producer.stateSaveSucceeded() && saved == goldenState);
    consumer.setStateInformation(golden.data(), 32);
    check("CHN1 roundtrip restores all six controls", consumer.stateWasAccepted() && consumer.settings() == producer.settings());
    bool stable = true;
    for (int n = 0; n < 10; ++n)
    { consumer.getStateInformation(saved); consumer.setStateInformation(saved.getData(), int(saved.getSize())); stable = stable && saved == goldenState && consumer.stateWasAccepted(); }
    check("Ten CHN1 cycles preserve canonical bytes", stable);
    const auto reject = [&](const juce::String &name, const void *data, int size)
    { const auto before = consumer.settings(); consumer.setStateInformation(data, size); check(name, !consumer.stateWasAccepted() && consumer.settings() == before); };
    reject("Null state preserves targets", nullptr, 32); reject("Zero state preserves targets", nullptr, 0);
    reject("Truncated state preserves targets", golden.data(), 31); reject("Extra state preserves targets", golden.data(), 33);
    auto bad = golden; bad[3] = '2'; reject("Unknown state version preserves targets", bad.data(), 32);
    bad = {}; reject("Zero-filled state preserves targets", bad.data(), 32);
    for (int n = 20; n < 32; ++n)
    { bad = golden; bad[std::size_t(n)] = 2; reject("Malformed boolean/reserved field " + juce::String(n), bad.data(), 32); }
    for (int n = 0; n < 4; ++n) for (float v : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -25.f, 21.f})
    { bad = golden; writeFloat(bad.data() + 4 + 4 * n, v); reject("Invalid float field " + juce::String(n), bad.data(), 32); }
    ChannelAlignmentSettings portable; check("Portable CHN1 decoder accepts adapter bytes",
        ChannelAlignmentKernel::decodeState(golden.data(), 32, portable) && portable == producer.settings());
    const auto before = portable; check("Portable decode rejects atomically",
        !ChannelAlignmentKernel::decodeState(bad.data(), 32, portable) && portable == before);
    producer.prepareToPlay(48000, 1); consumer.prepareToPlay(48000, 1);
    Audio recall = sourceAudio(4003), firstRecall(recall), secondRecall(recall); run(producer, firstRecall); run(consumer, secondRecall);
    check("Restored state reproduces PCM", error(firstRecall, secondRecall) == 0);
    check("Strict plain controls reject invalid ranges and booleans", consumer.getParameters().size() == 6
        && !consumer.setParameterPlain("unknown", 0) && !consumer.setParameterPlain("leftGainDb", -24.01f)
        && !consumer.setParameterPlain("rightGainDb", 6.01f) && !consumer.setParameterPlain("leftDelayMs", -.001f)
        && !consumer.setParameterPlain("rightDelayMs", 20.001f) && !consumer.setParameterPlain("leftInvert", .5f)
        && !consumer.setParameterPlain("rightInvert", std::numeric_limits<float>::quiet_NaN()));
    auto *rawGain = dynamic_cast<juce::AudioParameterFloat *>(producer.getParameters()[0]);
    if (rawGain) rawGain->setValueNotifyingHost(std::numeric_limits<float>::quiet_NaN());
    producer.getStateInformation(saved); Audio fault = sourceAudio(97); producer.processBlock(fault, midi);
    check("Invalid raw float fails capture and clears output", rawGain && !producer.stateSaveSucceeded() && saved.getSize() == 0 && fault.getMagnitude(0, 97) == 0);
    producer.setStateInformation(golden.data(), 32);
    auto *rawBool = dynamic_cast<juce::AudioParameterBool *>(producer.getParameters()[4]);
    if (rawBool) rawBool->setValueNotifyingHost(.5f);
    producer.getStateInformation(saved); fault = sourceAudio(97); producer.processBlock(fault, midi);
    check("Invalid raw boolean fails closed", rawBool && !producer.stateSaveSucceeded() && fault.getMagnitude(0, 97) == 0);
    producer.setStateInformation(golden.data(), 32); producer.getStateInformation(saved);
    check("Valid state repairs invalid raw boolean", producer.stateWasAccepted() && producer.stateSaveSucceeded() && saved == goldenState);
    Calibration nonfinite; nonfinite.setParameterPlain("leftDelayMs", 20); nonfinite.prepareToPlay(48000, 1);
    Audio invalidAudio(2, 2001); invalidAudio.clear(); invalidAudio.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
    invalidAudio.setSample(1, 0, std::numeric_limits<float>::infinity()); run(nonfinite, invalidAudio);
    check("Nonfinite input does not enter delayed history", invalidAudio.getMagnitude(0, 2001) == 0);
    for (const bool overflow : {false, true})
    {
        constexpr int tap = 24;
        constexpr int faultInput = int(ChannelAlignmentKernel::delayCapacity) + 5;
        const int faultOutput = faultInput + (overflow ? tap : 0);
        Calibration recovering;
        recovering.setParameterPlain("leftDelayMs", .5f);
        if (overflow) recovering.setParameterPlain("leftGainDb", 6.f);
        recovering.prepareToPlay(48000, 97);
        Audio signal(2, faultOutput + 2 * tap + 10);
        for (int n = 0; n < signal.getNumSamples(); ++n)
        {
            signal.setSample(0, n, n <= faultInput ? .125f : .25f);
            signal.setSample(1, n, .0625f);
        }
        signal.setSample(0, faultInput, overflow ? std::numeric_limits<float>::max()
                                                : std::numeric_limits<float>::quiet_NaN());
        run(recovering, signal);
        const double gain = overflow ? std::pow(10., 6. / 20.) : 1.;
        bool clean = true;
        for (int n = 0; n < signal.getNumSamples(); ++n)
        {
            const double left = n < tap ? 0. : n < faultOutput ? .125 * gain
                : n <= faultOutput + tap ? 0. : .25 * gain;
            clean &= signal.getSample(0, n) == float(left) && signal.getSample(1, n) == .0625f;
        }
        check(overflow ? "Gain overflow invalidates old delayed samples after ring wrap"
                       : "Nonfinite input invalidates old delayed samples after ring wrap", clean);
    }
    bool ratesRejected = true;
    for (double rate : {0., 8000., 48000.5, 352800.5, std::nextafter(384000., 0.), 768000., std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
    { Calibration p; p.prepareToPlay(rate, 1); Audio b = sourceAudio(97); p.processBlock(b, midi); ratesRejected = ratesRejected && !p.isPrepared() && b.getMagnitude(0, 97) == 0; }
    check("Unsupported and nonfinite rates refuse preparation", ratesRejected);
    Calibration stopped; Audio stoppedAudio = sourceAudio(97); stopped.processBlock(stoppedAudio, midi);
    check("Unprepared output clears", stoppedAudio.getMagnitude(0, 97) == 0);
    stopped.prepareToPlay(48000, 0); check("Zero prepare block size rejects", !stopped.isPrepared());
    stopped.prepareToPlay(48000, 1); stopped.releaseResources(); stoppedAudio = sourceAudio(97); stopped.processBlock(stoppedAudio, midi);
    check("Release clears histories/output and rate", !stopped.isPrepared() && stoppedAudio.getMagnitude(0, 97) == 0);
    stopped.prepareToPlay(48000, 1); Audio mono(1, 97); mono.clear(); mono.setSample(0, 0, 1); stopped.processBlock(mono, midi);
    check("Nonstereo callback fails closed", mono.getMagnitude(0, 97) == 0);
    check("Finite 20 ms history tail and intentional zero PDC", stopped.getTailLengthSeconds() == .02 && stopped.getLatencySamples() == 0);
    auto *result = new juce::DynamicObject(); result->setProperty("failed", failed); result->setProperty("count", cases.size());
    result->setProperty("cases", juce::var(cases)); result->setProperty("claimLimit",
        "Synthetic offline integer-delay, gain/polarity, state and transition checks only. Crossfade transitions may comb. "
        "No measured acoustic alignment, perceptual benefit, hardware, installation or realtime deadline claim.");
    return juce::var(result);
}
} // namespace aura
