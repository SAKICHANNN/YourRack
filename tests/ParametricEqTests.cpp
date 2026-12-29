#include "audio/ParametricEqProcessor.h"
#include "audio/LinearParametricEq.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <random>
#include <chrono>
#include <functional>
#include <thread>

namespace aura
{
namespace
{
using Eq = ParametricEqProcessor;
using Audio = juce::AudioBuffer<float>;
using Complex = std::complex<double>;
constexpr double twoPi = juce::MathConstants<double>::twoPi;
constexpr std::array<int, 8> blocks{1, 127, 8192, 3, 509, 64, 4096, 31};
constexpr std::array<const char *, 14> ids{"preamp", "band1Hz", "band1Gain", "band2Hz", "band2Gain",
    "band3Hz", "band3Gain", "band4Hz", "band4Gain", "band5Hz", "band5Gain", "band2Q", "band3Q", "band4Q"};
constexpr std::array<float, 14> goldenValues{-6,125,3,500,-4,1500,6,5000,-2,10000,5,.5f,2,2};
void configure(Eq &eq)
{
    for (size_t n = 0; n < ids.size(); ++n) eq.setParameterPlain(ids[n], goldenValues[n]);
}
void run(Eq &eq, Audio &audio, bool variable = true)
{
    juce::MidiBuffer midi;
    int offset = 0; size_t index = 0;
    while (offset < audio.getNumSamples())
    {
        const int count = std::min(variable ? blocks[index++ % blocks.size()] : audio.getNumSamples(),
                                   audio.getNumSamples() - offset);
        std::array<float *, 2> pointers{audio.getWritePointer(0, offset), audio.getWritePointer(1, offset)};
        Audio view(pointers.data(), 2, count);
        eq.processBlock(view, midi);
        offset += count;
    }
}
double error(const Audio &a, const Audio &b)
{
    double maximum = 0;
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < a.getNumSamples(); ++n)
            maximum = std::max(maximum, std::abs(double(a.getSample(ch, n)) - b.getSample(ch, n)));
    return maximum;
}
Audio randomInput(int samples)
{
    Audio audio(2, samples);
    std::mt19937 engine(8127);
    std::uniform_real_distribution<float> distribution(-.125f, .125f);
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < samples; ++n) audio.setSample(ch, n, distribution(engine));
    return audio;
}
Audio tone(double rate, double hz, int samples)
{
    Audio audio(2, samples);
    for (int n = 0; n < samples; ++n)
    {
        const float x = float(.125 * std::cos(twoPi * hz * n / rate));
        audio.setSample(0, n, x); audio.setSample(1, n, -.5f * x);
    }
    return audio;
}
double measuredDb(const Audio &input, const Audio &output)
{
    double dry = 0, wet = 0;
    const int start = input.getNumSamples() - 48000;
    for (int n = start; n < input.getNumSamples(); ++n)
    {
        dry += double(input.getSample(0, n)) * input.getSample(0, n);
        wet += double(output.getSample(0, n)) * output.getSample(0, n);
    }
    return 10 * std::log10(wet / dry);
}
// Independent BLT oracle: substitute s = k(1-z^-1)/(1+z^-1) in the
// cookbook's analogue prototypes, rather than reusing the production RBJ
// trig coefficient path. Its recurrence is direct form I, not production TDF2.
struct Reference
{
    struct Section
    {
        std::array<double, 3> b{}, a{};
        std::array<std::array<double, 4>, 2> state{};
    };
    std::array<Section, 5> sections{};
    double gain;
    Reference(const Eq::Settings &settings, double rate) : gain(std::pow(10., settings.preampDb / 20.))
    {
        for (size_t n = 0; n < sections.size(); ++n)
        {
            const auto &band = settings.bands[n]; auto &section = sections[n];
            if (band.gainDb == 0) { section.b = {1,0,0}; section.a = {1,0,0}; continue; }
            const double A = std::pow(10., band.gainDb / 40.);
            std::array<double, 3> numerator, denominator; // s^2, s, constant
            if (band.type == Eq::BandType::bell)
            {
                numerator = {1,A / band.q,1}; denominator = {1,1 / (A * band.q),1};
            }
            else if (band.type == Eq::BandType::lowShelf)
            {
                numerator = {A,A * std::sqrt(2 * A),A * A}; denominator = {A,std::sqrt(2 * A),1};
            }
            else
            {
                numerator = {A * A,A * std::sqrt(2 * A),A}; denominator = {1,std::sqrt(2 * A),A};
            }
            const double k = 1 / std::tan(juce::MathConstants<double>::pi
                * std::min(double(band.frequencyHz), .45 * rate) / rate);
            const auto transform = [k](const std::array<double, 3> &p)
            {
                return std::array<double,3>{p[0] * k * k + p[1] * k + p[2],
                    2 * (p[2] - p[0] * k * k), p[0] * k * k - p[1] * k + p[2]};
            };
            section.b = transform(numerator); section.a = transform(denominator);
            const double a0 = section.a[0];
            for (int j = 0; j < 3; ++j) { section.b[size_t(j)] /= a0; section.a[size_t(j)] /= a0; }
        }
    }
    double tick(size_t ch, double x)
    {
        x *= gain;
        for (auto &section : sections)
        {
            auto &h = section.state[ch];
            const double y = section.b[0] * x + section.b[1] * h[0] + section.b[2] * h[1]
                - section.a[1] * h[2] - section.a[2] * h[3];
            h = {x,h[0],y,h[2]}; x = y;
        }
        return x;
    }
    double response(double rate, double hz) const
    {
        const auto z = std::polar(1., -twoPi * hz / rate);
        Complex h = gain;
        for (const auto &s : sections)
            h *= (s.b[0] + s.b[1] * z + s.b[2] * z * z)
                / (s.a[0] + s.a[1] * z + s.a[2] * z * z);
        return 20 * std::log10(std::abs(h));
    }
};
Audio referenceAudio(const Eq::Settings &settings, double rate, const Audio &input)
{
    Reference reference(settings, rate); Audio output(input);
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < input.getNumSamples(); ++n)
            output.setSample(ch, n, float(reference.tick(size_t(ch), input.getSample(ch, n))));
    return output;
}
void writeLE(uint8_t *destination, float value)
{
    const auto bits = std::bit_cast<uint32_t>(value);
    for (int n = 0; n < 4; ++n) destination[n] = uint8_t(bits >> (8 * n));
}
Complex firResponse(const std::vector<float>& taps, double rate, double hz)
{
    // Direct polynomial evaluation of actual stored floats, independent of
    // the designer's FFT and the runtime convolution implementations.
    const auto step = std::polar(1., -twoPi * hz / rate);
    Complex value{}, rotation{1, 0};
    for (const float tap : taps) { value += double(tap) * rotation; rotation *= step; }
    return value;
}
void linearChecks(const std::function<void(const juce::String&, bool, double, double)>& check)
{
    for (double rate : {8000., 48000., 48000.5, 96000., 384000.})
    {
        Eq effect(Eq::PhaseMode::linearPhase); configure(effect); effect.prepareToPlay(rate, 256);
        const auto taps = effect.linearPreparedImpulse();
        const int delay = effect.getLatencySamples();
        bool geometry = effect.isPrepared() && effect.preparedSampleRate() == rate && !taps.empty()
            && effect.linearTapCount() == taps.size() && delay == 256 + int((taps.size() - 1) / 2)
            && effect.preparedInputHistorySamples() >= taps.size() + 255;
        for (size_t n = 0; n < taps.size(); ++n) geometry &= taps[n] == taps[taps.size() - 1 - n];
        check("Linear PEQ actual-rate symmetric FIR and declared complete delay " + juce::String(rate, 1), geometry, delay, delay);
        double magnitudeError = 0, phaseError = 0;
        const Reference analytic(effect.settings(), rate);
        for (double hz : {0.,20.,80.,125.,300.,500.,1000.,1500.,3000.,5000.,10000.,20000.,rate * .45,rate * .5})
        {
            if (hz > rate * .5 || taps.empty()) continue;
            const auto measured = firResponse(taps, rate, hz);
            magnitudeError = std::max(magnitudeError, std::abs(20 * std::log10(std::abs(measured)) - analytic.response(rate, hz)));
            const auto aligned = measured * std::polar(1., twoPi * hz / rate * double(effect.linearGroupDelaySamples()));
            phaseError = std::max(phaseError, std::abs(std::arg(aligned)));
        }
        check("Linear PEQ stored FIR matches independent BLT magnitude without fitting " + juce::String(rate, 1),
            geometry && magnitudeError <= .100001 && effect.linearMaximumErrorDb() <= .10, magnitudeError, .100001);
        check("Linear PEQ stored FIR has constant delay at independent frequencies " + juce::String(rate, 1),
            geometry && phaseError < 1e-5, phaseError, 1e-5);
        if (!geometry) continue;
        const int count = int(taps.size()) + 256 + 19;
        Audio impulse(2, count); impulse.clear(); impulse.setSample(0, 0, .125f); impulse.setSample(1, 17, -.0625f);
        run(effect, impulse);
        double pcmError = 0;
        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < count; ++n)
        {
            const int at = n - 256 - (ch ? 17 : 0);
            const double expected = at >= 0 && size_t(at) < taps.size() ? double(taps[size_t(at)]) * (ch ? -.0625 : .125) : 0;
            const double actual = impulse.getSample(ch, n);
            if (!std::isfinite(actual)) pcmError = std::numeric_limits<double>::infinity();
            else pcmError = std::max(pcmError, std::abs(actual - expected));
        }
        check("Linear PEQ real stereo impulse equals delayed admitted FIR through arbitrary callbacks " + juce::String(rate, 1),
            pcmError < 2e-7, pcmError, 2e-7);
        effect.releaseResources();
    }
    {
        constexpr double rate = 48000;
        Eq standard(Eq::PhaseMode::linearPhase), compact(Eq::PhaseMode::linearPhase, true);
        standard.prepareToPlay(rate, 256);
        compact.prepareToPlay(rate, 256);
        const auto delay = compact.getLatencySamples();
        check("Short linear PEQ starts at 4095 taps without changing the standard linear delay",
            compact.isPrepared() && compact.linearTapCount() == 4095 && delay == 2303
                && standard.isPrepared() && standard.linearTapCount() == 16383 && standard.getLatencySamples() == 8447,
            delay, 2303);
        standard.releaseResources();

        // Exercise the short FIR's uniform convolver with a nonzero live edit.
        juce::MidiBuffer midi;
        Audio block(2, 256);
        const auto service = [&]
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
            while (compact.linearEditPending() && std::chrono::steady_clock::now() < deadline)
            {
                block.clear();
                compact.processBlock(block, midi);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };
        compact.setParameterPlain("band3Gain", -6);
        service();
        const auto applied = compact.linearAudibleSettings();
        const auto taps = compact.linearPreparedImpulse();
        double peakError = 0, phaseError = 0;
        const Reference wanted(applied, rate);
        for (const double hz : {0., 21., 83., 500., 917., 1000., 1131., 3720., 17302., rate * .5})
        {
            const auto H = firResponse(taps, rate, hz);
            peakError = std::max(peakError, std::abs(20 * std::log10(std::abs(H)) - wanted.response(rate, hz)));
            phaseError = std::max(phaseError, std::abs(std::arg(H * std::polar(1., twoPi * hz / rate * 2047))));
        }
        check("Short linear PEQ applies a bell edit at fixed delay and meets independent response checks",
            compact.linearRequestedIsAudible() && applied.bands[2].gainDb == -6 && compact.getLatencySamples() == delay
                && taps.size() == 4095 && compact.linearMaximumErrorDb() <= .10 && peakError <= .10 && phaseError < 1e-5,
            peakError, .10);

        Eq narrow;
        narrow.setParameterPlain("band3Hz", 80);
        narrow.setParameterPlain("band3Gain", -8);
        narrow.setParameterPlain("band3Q", 4);
        juce::MemoryBlock request, saved;
        narrow.getStateInformation(request);
        compact.setStateInformation(request.getData(), int(request.getSize()));
        service();
        compact.getStateInformation(saved);
        check("Short linear PEQ keeps the applied filter when a live bass edit needs more taps",
            !compact.linearEditPending() && compact.linearError().contains("0.10 dB") && !compact.linearRequestedIsAudible()
                && compact.getLatencySamples() == delay && compact.linearPreparedImpulse() == taps && saved.isEmpty(),
            compact.getLatencySamples(), delay);

        compact.prepareToPlay(rate, 256);
        check("Stopped short linear PEQ grows for the retained bass edit without relaxing accuracy",
            compact.isPrepared() && compact.linearAudibleSettings() == narrow.settings() && compact.linearTapCount() > 4095
                && compact.getLatencySamples() > delay && compact.linearMaximumErrorDb() <= .10,
            compact.linearMaximumErrorDb(), .10);
    }
    {
        Eq effect(Eq::PhaseMode::linearPhase);
        for (int band : {2,3,4})
        { effect.setParameterPlain("band" + juce::String(band) + "Hz", 1000); effect.setParameterPlain("band" + juce::String(band) + "Gain", 12); }
        effect.prepareToPlay(48000, 256);
        const auto taps = effect.linearPreparedImpulse();
        const double centre = taps.empty() ? 0 : 20 * std::log10(std::abs(firResponse(taps, 48000, 1000)));
        check("Linear PEQ retains overlapping +36dB target beyond GraphicEQ point range without normalization",
            effect.isPrepared() && std::abs(centre - 36) <= .10, centre, 36);
        effect.releaseResources();
    }
    {
        Eq effect(Eq::PhaseMode::linearPhase);
        for (int band : {2,3,4})
        {
            effect.setParameterPlain("band" + juce::String(band) + "Hz", 20);
            effect.setParameterPlain("band" + juce::String(band) + "Gain", 12);
            effect.setParameterPlain("band" + juce::String(band) + "Q", 8);
        }
        const auto requested = effect.settings(); effect.prepareToPlay(384000, 256);
        juce::MemoryBlock draft; effect.getStateInformation(draft); EqSettings decoded;
        check("Linear PEQ legal but unrepresentable narrow high-rate target refuses honestly and keeps requested draft",
            !effect.isPrepared() && effect.getLatencySamples() == 0 && effect.linearError().contains("0.10 dB")
            && effect.settings() == requested && effect.stateSaveSucceeded()
            && ParametricEqKernel::decodeState(draft.getData(), draft.getSize(), decoded) && decoded == requested, 0, 0);
    }
    for (const bool shortFir : {false, true})
    {
        constexpr double rate = 48000;
        Eq effect(Eq::PhaseMode::linearPhase, shortFir);
        configure(effect);
        effect.prepareToPlay(rate, 256);
        const auto taps = effect.linearTapCount();
        const int delay = effect.getLatencySamples();
        const auto initial = effect.linearPreparedImpulse();
        Audio block(2, 256);
        juce::MidiBuffer midi;
        bool applied = effect.isPrepared();
        double worstDifference = 0;
        for (const float gain : {-1.f, -17.f, -6.f})
        {
            effect.setParameterPlain("preamp", gain);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!effect.linearRequestedIsAudible() && std::chrono::steady_clock::now() < deadline)
            {
                block.clear();
                effect.processBlock(block, midi);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            LinearParametricEq::Design independent;
            std::string failure;
            const bool designed = LinearParametricEq::design(effect.settings(), rate, taps, independent, failure);
            const auto heard = effect.linearPreparedImpulse();
            applied &= designed && effect.linearRequestedIsAudible() && effect.linearAudibleSettings() == effect.settings()
                && effect.linearMaximumErrorDb() <= .10 && effect.getLatencySamples() == delay
                && heard.size() == taps && heard.size() == independent.impulse.size();
            if (heard.size() == independent.impulse.size())
                for (size_t n = 0; n < heard.size(); ++n)
                    worstDifference = std::max(worstDifference, std::abs(double(heard[n]) - independent.impulse[n]));
        }
        check(juce::String(shortFir ? "Short Linear PEQ" : "Linear PEQ") + " nonflat preamp edits match a fresh FIR design and return to the original taps",
              applied && effect.linearPreparedImpulse() == initial && worstDifference <= 1e-7, worstDifference, 1e-7);
    }
    {
        std::atomic<uint64_t> changes{0};
        Eq effect(Eq::PhaseMode::linearPhase); effect.observeLinearChanges(&changes); effect.prepareToPlay(48000, 256);
        const auto taps = effect.linearTapCount(), history = effect.preparedInputHistorySamples();
        const int latency = effect.getLatencySamples(); juce::MidiBuffer midi; Audio block(2, 256);
        bool finite = true; double peak = 0;
        const auto process = [&]
        {
            for (int n = 0; n < 256; ++n) { block.setSample(0,n,.125f); block.setSample(1,n,-.0625f); }
            effect.processBlock(block, midi);
            for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 256; ++n)
            { const double value = block.getSample(ch,n); finite &= std::isfinite(value); peak = std::max(peak,std::abs(value)); }
        };
        for (size_t n = 0; n < history / 256 + 2; ++n) process();
        effect.setParameterPlain("preamp", -6);
        juce::MemoryBlock state; effect.getStateInformation(state);
        check("Linear PEQ prepared save rejects requested controls before worker polling",
            effect.linearEditPending() && !effect.linearRequestedIsAudible() && state.isEmpty() && !effect.stateSaveSucceeded(), 0, 0);
        const auto waitApplied = [&]
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            while (!effect.linearRequestedIsAudible() && std::chrono::steady_clock::now() < deadline)
            { process(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
            process();
            return effect.linearRequestedIsAudible();
        };
        bool applied = waitApplied();
        double pcmError = std::abs(double(block.getSample(0,255)) - .125 * std::pow(10., -.3));
        check("Linear PEQ headless async preamp update changes actual PCM at fixed taps latency and history",
            applied && pcmError < 1e-6 && effect.linearTapCount() == taps && effect.getLatencySamples() == latency
            && effect.preparedInputHistorySamples() == history && changes.load() > 0, pcmError, 1e-6);
        const auto beforeDrag = effect.linearAudibleSettings();
        bool advancedDuringDrag = false; int drag = 0;
        const auto dragDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!advancedDuringDrag && std::chrono::steady_clock::now() < dragDeadline)
        {
            effect.setParameterPlain("preamp", float(-12 + drag++ % 8)); process();
            advancedDuringDrag = effect.linearAudibleSettings() != beforeDrag;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        effect.setParameterPlain("preamp", -3);
        applied &= waitApplied();
        pcmError = std::abs(double(block.getSample(0,255)) - .125 * std::pow(10., -.15));
        check("Linear PEQ progresses during sustained drag then coalesces to the latest tuning without an editor",
            advancedDuringDrag && applied && effect.linearAudibleSettings() == effect.settings() && pcmError < 1e-6, pcmError, 1e-6);
        Eq profile; configure(profile); profile.setParameterPlain("preamp", -9);
        juce::MemoryBlock profileState; profile.getStateInformation(profileState);
        effect.setStateInformation(profileState.getData(), int(profileState.getSize()));
        applied &= effect.stateWasAccepted() && waitApplied();
        effect.getStateInformation(state);
        check("Linear PEQ prepared EQP1 profile restore is a live coherent request and saves only after audio adoption",
            applied && effect.stateSaveSucceeded() && state == profileState && effect.linearAudibleSettings() == profile.settings(), 0, 0);
        const auto heard = effect.linearAudibleSettings();
        const auto heardImpulse = effect.linearPreparedImpulse();
        double heardDcGain = 0; for (const float tap : heardImpulse) heardDcGain += double(tap);
        // Submit one coherent target. Three individual user edits may validly
        // adopt an intermediate request before the final one is refused.
        Eq refused; refused.setStateInformation(profileState.getData(), int(profileState.getSize()));
        refused.setParameterPlain("band3Hz",20); refused.setParameterPlain("band3Gain",12); refused.setParameterPlain("band3Q",8);
        juce::MemoryBlock refusedState; refused.getStateInformation(refusedState);
        effect.setStateInformation(refusedState.getData(), int(refusedState.getSize()));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (effect.linearEditPending() && std::chrono::steady_clock::now() < deadline)
        { process(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        process(); effect.getStateInformation(state);
        // Retention is exact relative to the admitted finite FIR, not the
        // ideal analytic target (whose separate tolerance remains 0.10 dB).
        pcmError = std::abs(double(block.getSample(0,255)) - .125 * heardDcGain);
        check("Linear PEQ fixed-length quality refusal retains audible PCM and refuses to save unapplied controls",
            !effect.linearEditPending() && !effect.linearRequestedIsAudible() && effect.linearError().contains("0.10 dB")
            && effect.linearAudibleSettings() == heard && effect.linearPreparedImpulse() == heardImpulse
            && effect.stateWasAccepted() && state.isEmpty() && !effect.stateSaveSucceeded() && pcmError < 1e-6,
            pcmError, 1e-6);
        const auto draft = effect.settings(); effect.releaseResources(); effect.getCurrentProfileState(state);
        EqSettings decoded;
        check("Linear PEQ release cancels work preserves requested EQP1 draft and latches unadopted outcome",
            effect.linearEditCancelledOnRelease() && !effect.isPrepared() && effect.settings() == draft
            && effect.stateSaveSucceeded() && ParametricEqKernel::decodeState(state.getData(),state.getSize(),decoded) && decoded == draft, 0, 0);
        effect.releaseResources();
        effect.observeLinearChanges(nullptr);
        check("Linear PEQ repeated release keeps cancellation outcome and all observed transition PCM is finite",
            effect.linearEditCancelledOnRelease() && finite && peak < .13, peak, .13);
    }
    {
        Eq effect(Eq::PhaseMode::linearPhase); effect.prepareToPlay(48000,256);
        effect.setParameterPlain("preamp",-6); const auto requested = effect.settings(); effect.releaseResources();
        juce::MemoryBlock draft; effect.getStateInformation(draft);
        check("Linear PEQ immediate pending release retains intent and permits only an unprepared draft save",
            effect.linearEditCancelledOnRelease() && effect.settings() == requested && effect.stateSaveSucceeded() && draft.getSize() == 60, 0, 0);
        effect.prepareToPlay(48000,256);
        check("Linear PEQ stopped reprepare explicitly adopts requested settings and clears old cancellation",
            effect.isPrepared() && effect.linearRequestedIsAudible() && !effect.linearEditCancelledOnRelease(), 0, 0);
        Audio block(2,256); juce::MidiBuffer midi;
        const auto process = [&]
        {
            for (int ch=0;ch<2;++ch) for(int n=0;n<256;++n) block.setSample(ch,n,.125f);
            effect.processBlock(block,midi);
        };
        for(size_t n=0;n<effect.preparedInputHistorySamples()/256+2;++n) process();
        const auto heard = effect.linearAudibleSettings(); effect.setParameterPlain("preamp",-12);
        bool partial = false;
        const double oldValue = .125*std::pow(10.,-.3), nextValue = .125*std::pow(10.,-.6);
        const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
        while(!partial && std::chrono::steady_clock::now()<deadline)
        {
            process(); const double sample=block.getSample(0,255);
            partial=sample<oldValue-1e-6 && sample>nextValue+1e-6;
            if(!partial) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        effect.releaseResources();
        effect.getStateInformation(draft); EqSettings decoded;
        check("Linear PEQ partial fade release never labels the unfinished target as a completed audible static kernel",
            partial && effect.linearEditCancelledOnRelease() && effect.linearAudibleSettings()==heard
            && effect.stateSaveSucceeded() && ParametricEqKernel::decodeState(draft.getData(),draft.getSize(),decoded)
            && decoded==effect.settings() && decoded.preampDb==-12, 0, 0);
    }
}
} // namespace
// Metamorphic audio check: unchanged linear filters must keep their complete
// response when only preamp changes. The reference processor never receives an
// edit; its output is multiplied by the separately declared queued gain fade.
juce::var runParametricPreampTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed, double metric = 0., double limit = 0.)
    {
        auto* item = new juce::DynamicObject;
        item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("metric", metric); item->setProperty("limit", limit);
        cases.add(juce::var(item)); if (!passed) ++failed;
    };
    struct Edit { int frame; float db; };
    for (double rate : {8000., 44100., 48000., 192000., 384000.})
        for (int scenario = 0; scenario < 3; ++scenario)
        {
            Eq reference, whole, fragmented;
            const float initialPreamp = scenario == 0 ? 0.f : scenario == 1 ? -24.f : -6.f;
            for (auto* processor : {&reference, &whole, &fragmented})
            {
                processor->setParameterPlain("preamp", initialPreamp);
                processor->setParameterPlain("band2Hz", 20);
                processor->setParameterPlain("band2Gain", 12);
                processor->setParameterPlain("band2Q", 8);
                if (scenario == 2)
                {
                    processor->setParameterPlain("band1Gain", -3);
                    processor->setParameterPlain("band3Gain", 6);
                    processor->setParameterPlain("band4Gain", -5);
                    processor->setParameterPlain("band5Gain", 2);
                }
                processor->prepareToPlay(rate, 8192);
            }
            const auto original = reference.settings();
            const auto signal = [rate](int start, int count)
            {
                Audio audio(2, count);
                for (int n = 0; n < count; ++n)
                {
                    const double phase = twoPi * (start + n) / rate;
                    audio.setSample(0, n, float(.02 * std::cos(20 * phase) + .003 * std::sin(997 * phase)));
                    audio.setSample(1, n, float(-.009 * std::cos(20 * phase + .7) + .002 * std::cos(317 * phase)));
                }
                return audio;
            };
            const int warmFrames = int(3 * rate), fade = int(std::round(.02 * rate));
            for (int start = 0; start < warmFrames; start += 8192)
            {
                auto warm = signal(start, std::min(8192, warmFrames - start));
                Audio a(warm), b(warm); run(reference, warm); run(whole, a); run(fragmented, b);
            }
            const std::vector<Edit> edits = scenario == 0 ? std::vector<Edit>{{0, -.01f}}
                : scenario == 1 ? std::vector<Edit>{{0, 0.f}}
                : std::vector<Edit>{{0, -6.01f}, {173, -24.f}, {481, -3.f}, {1999, -6.f}};
            const int count = std::max(4096, 3 * fade + 4096);
            Audio input = signal(warmFrames, count), baseline(input), a(input), b(input);
            run(reference, baseline);
            const auto edited = [&](Eq& processor, Audio& audio, bool variable)
            {
                juce::MidiBuffer midi; int start = 0; size_t edit = 0, block = 0;
                while (start < count)
                {
                    if (edit < edits.size() && edits[edit].frame == start)
                        processor.setParameterPlain("preamp", edits[edit++].db);
                    const int end = edit < edits.size() ? edits[edit].frame : count;
                    const int length = std::min(end - start, variable ? blocks[block++ % blocks.size()] : 8192);
                    std::array<float*, 2> pointers{audio.getWritePointer(0, start), audio.getWritePointer(1, start)};
                    Audio view(pointers.data(), 2, length); processor.processBlock(view, midi); start += length;
                }
            };
            edited(whole, a, false); edited(fragmented, b, true);
            // Latest request is queued until the current 20ms transition has
            // completed. Never infer this envelope by fitting observed PCM.
            double from = 1, to = 1, requestedGain = 1, maximumError = 0, maximumExpected = 0;
            int progress = fade; size_t edit = 0; bool allFinite = true;
            for (int n = 0; n < count; ++n)
            {
                if (edit < edits.size() && edits[edit].frame == n)
                {
                    requestedGain = std::pow(10., double(edits[edit++].db - initialPreamp) / 20.);
                    if (progress == fade && requestedGain != to) { from = to; to = requestedGain; progress = 0; }
                }
                const double gain = progress < fade ? from + (to - from) * double(++progress) / fade : to;
                for (int ch = 0; ch < 2; ++ch)
                {
                    const double expected = double(baseline.getSample(ch, n)) * gain;
                    maximumExpected = std::max(maximumExpected, std::abs(expected));
                    const double observed = a.getSample(ch, n);
                    const bool finite = std::isfinite(expected) && std::isfinite(observed)
                        && std::isfinite(b.getSample(ch, n));
                    allFinite = allFinite && finite;
                    maximumError = std::max(maximumError, finite
                        ? std::abs(observed - expected) : std::numeric_limits<double>::infinity());
                }
                if (progress == fade && requestedGain != to) { from = to; to = requestedGain; progress = 0; }
            }
            const auto label = "Preamp history " + juce::String(int(rate)) + " scenario " + juce::String(scenario);
            check(label + " complete PCM gain envelope", maximumExpected > .001 && maximumError <= 2e-7, maximumError, 2e-7);
            check(label + " irregular block identity", allFinite && error(a, b) == 0, error(a, b), 0);
            juce::MemoryBlock state; whole.getStateInformation(state); EqSettings decoded;
            check(label + " bands state rate and PDC preserved", whole.stateSaveSucceeded()
                && ParametricEqKernel::decodeState(state.getData(), state.getSize(), decoded)
                && decoded.bands == original.bands && decoded.preampDb == whole.settings().preampDb
                && whole.getLatencySamples() == 0 && whole.preparedSampleRate() == rate);
        }
    // A real coefficient edit must keep its existing cold-bank policy. Store
    // complete PCM for byte-for-byte old/new comparison outside the probe.
    Eq changed; configure(changed); changed.prepareToPlay(48000, 256);
    Audio warm = tone(48000, 97, 48000); run(changed, warm);
    changed.setParameterPlain("band2Gain", 7); changed.setParameterPlain("preamp", -12);
    Audio coefficientChange = tone(48000, 97, 4096); run(changed, coefficientChange);
    juce::MemoryOutputStream bytes;
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < coefficientChange.getNumSamples(); ++n) bytes.writeFloat(coefficientChange.getSample(ch, n));
    auto* result = new juce::DynamicObject;
    result->setProperty("count", cases.size()); result->setProperty("failed", failed);
    result->setProperty("cases", juce::var(cases));
    result->setProperty("coefficientChangePcm", bytes.getMemoryBlock().toBase64Encoding());
    result->setProperty("claimLimit", "Offline production minimum-phase PCM, independent declared gain envelope, queue/block/state/PDC checks. No live audio, UI gesture, perception, hardware or real-time deadline qualification.");
    return juce::var(result);
}

juce::var runParametricEqTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String &name, bool passed, double metric, double limit)
    {
        auto *item = new juce::DynamicObject();
        item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("metric", metric); item->setProperty("limit", limit);
        cases.add(juce::var(item)); if (!passed) ++failed;
    };
    for (double rate : {44100.,48000.,96000.})
    {
        Eq neutral; Audio input = randomInput(20003), output(input);
        neutral.prepareToPlay(rate, 512); run(neutral, output);
        const auto difference = error(input, output);
        check("Neutral exact float unity at " + juce::String(int(rate)), neutral.isPrepared()
            && neutral.getLatencySamples() == 0 && difference == 0, difference, 0);
        check("Published prepared rate at " + juce::String(int(rate)), neutral.preparedSampleRate() == rate,
            neutral.preparedSampleRate(), rate);
    }
    Eq schema;
    check("Five fixed band types and fourteen controls", schema.getParameters().size() == 14
        && schema.settings().bands[0].type == Eq::BandType::lowShelf
        && schema.settings().bands[4].type == Eq::BandType::highShelf, schema.getParameters().size(), 14);
    for (float gain : {-6.f,6.f})
    {
        Eq bell; bell.setParameterPlain("band3Gain", gain); bell.prepareToPlay(48000, 256);
        Audio input = tone(48000, 1000, 96000), output(input); run(bell, output);
        const double measured = measuredDb(input, output);
        check("Bell centre actual tone " + juce::String(gain) + " dB", std::abs(measured - gain) < .0001,
            std::abs(measured - gain), .0001);
        check("Bell centre target response " + juce::String(gain) + " dB",
            std::abs(Eq::responseDb(bell.settings(),48000,1000) - gain) < 1e-9,
            std::abs(Eq::responseDb(bell.settings(),48000,1000) - gain), 1e-9);
        for (bool low : {true,false})
        {
            Eq shelf; shelf.setParameterPlain(low ? "band1Gain" : "band5Gain", gain);
            const auto s = shelf.settings();
            const double dc = Eq::responseDb(s,48000,0), nyquist = Eq::responseDb(s,48000,24000);
            const double endpointError = std::max(std::abs(dc - (low ? gain : 0)),
                                                  std::abs(nyquist - (low ? 0 : gain)));
            check(juce::String(low ? "Low" : "High") + " shelf DC/Nyquist endpoints " + juce::String(gain),
                endpointError < 1e-8, endpointError, 1e-8);
            for (double hz : {0.,20.,1000.,20000.,24000.})
            {
                shelf.prepareToPlay(48000,256);
                Audio dry = tone(48000,hz,96000), wet(dry); run(shelf,wet);
                const double expected = Reference(s,48000).response(48000,hz);
                const double difference = std::abs(measuredDb(dry,wet) - expected);
                check(juce::String(low ? "Low" : "High") + " shelf actual tone " + juce::String(gain)
                    + " dB at " + juce::String(int(hz)) + " Hz", difference < .0002, difference,.0002);
            }
        }
    }
    for (double rate : {8000.,44100.,48000.,96000.,384000.})
    {
        Eq eq; configure(eq); eq.prepareToPlay(rate,256);
        Audio impulse(2,24003); impulse.clear(); impulse.setSample(0,0,.25f); impulse.setSample(1,19,-.125f);
        const auto expected = referenceAudio(eq.settings(),rate,impulse);
        Audio varied(impulse), whole(impulse); run(eq,varied);
        eq.prepareToPlay(rate,8192); run(eq,whole,false);
        const double referenceError = error(varied,expected), callbackError = error(varied,whole);
        check("Independent BLT/DF1 stereo impulse " + juce::String(int(rate)), referenceError < 1e-6,
            referenceError,1e-6);
        check("Variable versus whole callback " + juce::String(int(rate)), callbackError == 0,callbackError,0);
        double maximum = 0;
        for (double hz : {0.,20.,100.,1000.,rate * .4,rate * .5})
            maximum = std::max(maximum,std::abs(Eq::responseDb(eq.settings(),rate,hz)
                - Reference(eq.settings(),rate).response(rate,hz)));
        check("Independent BLT target response " + juce::String(int(rate)),maximum < 1e-6,maximum,1e-6);
    }
    Eq boostCut;
    boostCut.setParameterPlain("band2Hz",1000); boostCut.setParameterPlain("band2Gain",6);
    boostCut.setParameterPlain("band2Q",2); boostCut.setParameterPlain("band3Gain",-6);
    boostCut.setParameterPlain("band3Q",2); boostCut.prepareToPlay(48000,256);
    Audio source = randomInput(16001), cancelled(source); run(boostCut,cancelled);
    const auto cancellationError = error(source,cancelled);
    check("Equal-Q matching bell boost/cut cascade unity",cancellationError < 1e-6,cancellationError,1e-6);
    Eq aliased; configure(aliased); aliased.prepareToPlay(48000,256);
    Audio mono(1,3001), stereo(2,3001); mono.clear(); stereo.clear();
    mono.setSample(0,0,.125f); stereo.setSample(0,0,.125f); stereo.setSample(1,0,.125f);
    std::array<float *,2> shared{mono.getWritePointer(0),mono.getWritePointer(0)};
    Audio sharedView(shared.data(),2,mono.getNumSamples()); juce::MidiBuffer midi;
    aliased.processBlock(sharedView,midi); aliased.prepareToPlay(48000,256); run(aliased,stereo,false);
    double aliasError = 0;
    for (int n = 0; n < mono.getNumSamples(); ++n)
        aliasError = std::max(aliasError,std::abs(double(mono.getSample(0,n)) - stereo.getSample(0,n)));
    check("Aliased stereo channel pointers read before writes",aliasError == 0,aliasError,0);

    Eq trimFade; trimFade.prepareToPlay(48000,128); trimFade.setParameterPlain("preamp",-24);
    Audio first(2,100); first.clear();
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < first.getNumSamples(); ++n) first.setSample(ch,n,.125f);
    trimFade.processBlock(first,midi);
    double transitionError = 0;
    const double gain24 = std::pow(10.,-24. / 20.), gain12 = std::pow(10.,-12. / 20.);
    for (int n = 0; n < first.getNumSamples(); ++n)
    {
        const double w = double(n + 1) / 960;
        transitionError = std::max(transitionError,std::abs(double(first.getSample(0,n))
            - float(.125 * ((1 - w) + w * gain24))));
    }
    trimFade.setParameterPlain("preamp",-12); Audio retarget(2,1820);
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < retarget.getNumSamples(); ++n) retarget.setSample(ch,n,.125f);
    trimFade.processBlock(retarget,midi);
    for (int n = 0; n < retarget.getNumSamples(); ++n)
    {
        const int frame = 100 + n;
        const double w = frame < 960 ? double(frame + 1) / 960 : double(frame - 959) / 960;
        const double expected = frame < 960 ? .125 * ((1 - w) + w * gain24)
                                            : .125 * ((1 - w) * gain24 + w * gain12);
        transitionError = std::max(transitionError,std::abs(double(retarget.getSample(0,n)) - float(expected)));
    }
    check("Preamp exact 20 ms transition and latest queued retarget",transitionError <= 1e-8,transitionError,1e-8);

    // Real retargets while a fade is still active. Bounded observations for these
    // inputs, not a proof of click-free operation or all possible transitions.
    Eq moving; moving.prepareToPlay(48000,128); Audio movingBlock(2,127);
    bool finite = true; double peak = 0;
    for (int turn = 0; turn < 600; ++turn)
    {
        if (turn % 3 == 0)
        {
            for (int band = 1; band <= 5; ++band)
            {
                moving.setParameterPlain("band" + juce::String(band) + "Hz",turn % 2 ? 20.f : 20000.f);
                moving.setParameterPlain("band" + juce::String(band) + "Gain",turn % 2 ? 12.f : -12.f);
            }
            for (int band = 2; band <= 4; ++band)
                moving.setParameterPlain("band" + juce::String(band) + "Q",turn % 2 ? 8.f : .3f);
            moving.setParameterPlain("preamp",turn % 2 ? -24.f : 0.f);
        }
        for (int n = 0; n < movingBlock.getNumSamples(); ++n)
        {
            const float x = float(.01 * std::sin(twoPi * 997 * (turn * 127 + n) / 48000.));
            movingBlock.setSample(0,n,x); movingBlock.setSample(1,n,-x);
        }
        moving.processBlock(movingBlock,midi);
        for (int ch = 0; ch < 2; ++ch)
            for (int n = 0; n < movingBlock.getNumSamples(); ++n)
            {
                const double x = movingBlock.getSample(ch,n); finite = finite && std::isfinite(x);
                peak = std::max(peak,std::abs(x));
            }
    }
    check("Rapid extreme retarget observations finite and bounded",finite && peak < 20,peak,20);
    moving.setParameterPlain("band3Gain",3); moving.setParameterPlain("band3Hz",997);
    Audio settledInput = tone(48000,997,96000), settled(settledInput); run(moving,settled);
    const double settleError = std::abs(measuredDb(settledInput,settled)
        - Reference(moving.settings(),48000).response(48000,997));
    check("Latest queued target reaches independent steady response",settleError < .001,settleError,.001);

    Eq encoded, decoded; configure(encoded);
    std::array<uint8_t,60> golden{}; golden[0] = 'E'; golden[1] = 'Q'; golden[2] = 'P'; golden[3] = '1';
    for (size_t n = 0; n < goldenValues.size(); ++n) writeLE(golden.data() + 4 + 4 * n,goldenValues[n]);
    juce::MemoryBlock saved; encoded.getStateInformation(saved);
    const juce::MemoryBlock goldenState(golden.data(),golden.size());
    check("EQP1 independent fixed LE encoding",encoded.stateSaveSucceeded() && saved == goldenState,
        double(saved.getSize()),60);
    decoded.setStateInformation(golden.data(),int(golden.size()));
    check("EQP1 complete independent decode",decoded.stateWasAccepted() && decoded.settings() == encoded.settings(),0,0);
    const auto reject = [&](const juce::String &name,const void *data,int size)
    {
        const auto before = decoded.settings(); decoded.setStateInformation(data,size);
        check(name,!decoded.stateWasAccepted() && decoded.settings() == before,0,0);
    };
    reject("Null state all-or-nothing",nullptr,60); reject("Empty state rejected",nullptr,0);
    reject("Truncated state rejected",golden.data(),59); reject("Extra state bytes rejected",golden.data(),61);
    auto bad = golden; bad[3] = '2'; reject("Future state version rejected",bad.data(),60);
    for (size_t n = 0; n < goldenValues.size(); ++n)
        for (float value : {std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity(),-1000.f,100000.f})
        {
            bad = golden; writeLE(bad.data() + 4 + 4 * n,value);
            reject("Invalid state field " + juce::String(int(n)) + " value " + juce::String(value),bad.data(),60);
        }
    decoded.setStateInformation(golden.data(),60);
    Audio recallInput = randomInput(16003), beforeSave(recallInput), restored(recallInput);
    encoded.prepareToPlay(48000,512); decoded.prepareToPlay(48000,512); run(encoded,beforeSave); run(decoded,restored);
    check("Fresh instance restoration preserves PCM",decoded.stateWasAccepted() && error(beforeSave,restored) == 0,
        error(beforeSave,restored),0);
    decoded.reset(); Audio afterReset(recallInput); run(decoded,afterReset);
    check("Reset clears IIR histories and preserves settings",error(beforeSave,afterReset) == 0,error(beforeSave,afterReset),0);
    auto *control = dynamic_cast<juce::AudioParameterFloat *>(encoded.getParameters()[0]);
    if (control) control->setValueNotifyingHost(std::numeric_limits<float>::quiet_NaN());
    encoded.getStateInformation(saved);
    check("Invalid capture removes old bytes and reports failure",control && !encoded.stateSaveSucceeded()
        && saved.getSize() == 0,double(saved.getSize()),0);
    decoded.setStateInformation(saved.getData(),int(saved.getSize()));
    check("Failed empty capture remains an invalid restore",!decoded.stateWasAccepted(),0,0);
    encoded.setParameterPlain("preamp",-6); encoded.getStateInformation(saved);
    check("Capture recovers after parameter repair",encoded.stateSaveSucceeded() && saved == goldenState,0,0);
    check("Plain controls reject unknown and invalid values",!schema.setParameterPlain("unknown",1)
        && !schema.setParameterPlain("band1Hz",19) && !schema.setParameterPlain("band2Gain",13)
        && !schema.setParameterPlain("band2Q",.2f) && !schema.setParameterPlain("preamp",1)
        && !schema.setParameterPlain("preamp",std::numeric_limits<float>::infinity()),0,0);
    check("IIR tail not falsely finite",!std::isfinite(schema.getTailLengthSeconds()),0,0);
    for (double rate : {0.,7999.,384001.,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()})
    {
        Eq invalid; invalid.prepareToPlay(rate,512); Audio audio = randomInput(97); invalid.processBlock(audio,midi);
        check("Invalid rate refuses preparation and clears output",!invalid.isPrepared() && audio.getMagnitude(0,97) == 0,0,0);
    }
    Eq unprepared; Audio audio = randomInput(97); unprepared.processBlock(audio,midi);
    check("Unprepared clears output",audio.getMagnitude(0,97) == 0,0,0);
    unprepared.prepareToPlay(48000,0); check("Invalid prepare block size",!unprepared.isPrepared(),0,0);
    unprepared.prepareToPlay(48000,256); unprepared.releaseResources(); audio = randomInput(97);
    unprepared.processBlock(audio,midi);
    check("Release publishes zero rate and clears output",!unprepared.isPrepared() && unprepared.preparedSampleRate() == 0
        && audio.getMagnitude(0,97) == 0,0,0);
    Eq guard; configure(guard); guard.prepareToPlay(48000,256); Audio faults(2,128); faults.clear();
    faults.setSample(0,0,std::numeric_limits<float>::quiet_NaN());
    faults.setSample(1,0,std::numeric_limits<float>::infinity()); guard.processBlock(faults,midi);
    bool clean = true;
    for (int ch = 0; ch < 2; ++ch)
        for (int n = 0; n < faults.getNumSamples(); ++n) clean = clean && std::isfinite(faults.getSample(ch,n));
    check("Nonfinite input fault does not poison histories",clean,0,0);
    check("Invalid response arguments return NaN",std::isnan(Eq::responseDb(schema.settings(),0,1000))
        && std::isnan(Eq::responseDb(schema.settings(),48000,24001)),0,0);
    {
        Eq producer; configure(producer); juce::MemoryBlock state; producer.getStateInformation(state);
        EqSettings kernelSettings; const bool accepted=ParametricEqKernel::decodeState(state.getData(),state.getSize(),kernelSettings);
        check("Desktop EQP1 capture is accepted by device-free APO kernel",accepted&&kernelSettings==producer.settings(),0,0);
        for(double rate:{8000.,44100.,48000.,192000.})
        {
            ParametricEqKernel kernel; const bool prepared=kernel.prepare(kernelSettings,rate);
            const Audio input=randomInput(1031);const Audio reference=referenceAudio(kernelSettings,rate,input);
            double maximum=0;
            for(int n=0;n<input.getNumSamples();++n)for(int ch=0;ch<2;++ch)
                maximum=std::max(maximum,std::abs(kernel.tick(size_t(ch),input.getSample(ch,n))-reference.getSample(ch,n)));
            check("Device-free five-band kernel matches independent complete EQ oracle",prepared&&maximum<2e-7,maximum,2e-7);
        }
        const auto retained=kernelSettings;
        check("Kernel bad state leaves prior destination settings unchanged",!ParametricEqKernel::decodeState(nullptr,0,kernelSettings)&&kernelSettings==retained,0,0);
    }
    for(const bool late:{false,true})
    {
        Eq subject;
        const auto select=[&](bool original)
        {
            subject.setParameterPlain("band2Hz",original?60.f:3000.f);
            subject.setParameterPlain("band2Gain",original?12.f:-6.f);
            subject.setParameterPlain("band2Q",original?8.f:1.f);
            subject.setParameterPlain("preamp",original?-3.f:-12.f);
        };
        select(true);subject.prepareToPlay(48000,1);Reference warm(subject.settings(),48000),fresh(subject.settings(),48000);
        const auto value=[](int n){return float(.025*std::sin(twoPi*60*n/48000));};
        Audio block(2,1);
        for(int n=0;n<48000;++n)
        {const float x=value(n);block.setSample(0,0,x);block.setSample(1,0,-.5f*x);warm.tick(0,x);warm.tick(1,-.5f*x);subject.processBlock(block,midi);}
        select(false);Reference target(subject.settings(),48000);const int second=late?1440:960;double difference=0;
        for(int n=0;n<second+960;++n)
        {
            if(n==(late?1440:240))select(true);
            const float x=value(48000+n);const std::array<double,2> dry{x,-.5f*x};std::array<float,2> expected{};
            for(std::size_t ch=0;ch<2;++ch)
            {
                const double old=warm.tick(ch,dry[ch]),next=target.tick(ch,dry[ch]);
                const double returned=late&&n>=second?fresh.tick(ch,dry[ch]):old;
                const double weight=n<960?double(n+1)/960:n>=second?double(n-second+1)/960:0;
                expected[ch]=float(n<960?(1-weight)*old+weight*next:n<second?next:(1-weight)*next+weight*returned);
                block.setSample(int(ch),0,float(dry[ch]));
            }
            subject.processBlock(block,midi);
            for(int ch=0;ch<2;++ch)difference=std::max(difference,std::abs(double(block.getSample(ch,0))-expected[size_t(ch)]));
        }
        check(late?"Later return to original PEQ uses fresh history":"Queued return to original PEQ retains continuous original history",difference<=1e-6,difference,1e-6);
    }
    linearChecks(check);
    const auto preamp = runParametricPreampTests();
    if (const auto* added = preamp["cases"].getArray())
        for (const auto& item : *added)
            check(item["name"].toString(), bool(item["passed"]), double(item["metric"]), double(item["limit"]));
    auto *result = new juce::DynamicObject();
    result->setProperty("failed",failed); result->setProperty("count",cases.size()); result->setProperty("cases",juce::var(cases));
    result->setProperty("claimLimit","Synthetic offline EQ transfer, recurrence, transition and state checks only; "
        "transition bounds apply to tested inputs, without click-free, perceptual, realtime deadline, driver or hardware claims.");
    return juce::var(result);
}
} // namespace aura
