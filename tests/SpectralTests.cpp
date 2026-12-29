#include "audio/SpectralProcessor.h"
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <bit>
#include <functional>
#include <tuple>

namespace aura
{
namespace
{
using Audio = juce::AudioBuffer<float>;
// Independent numeric expectations for tested rates, not the producer's selector.
int expectedFftSize(double rate)
{
    if (rate == 88200 || rate == 96000) return 4096;
    if (rate == 176400 || rate == 192000) return 8192;
    if (rate == 384000) return 16384;
    return 2048;
}
Audio render(SpectralProcessor &p, const Audio &input, double rate, bool fixedChunks = false,
             juce::Array<juce::var>* timingObservations = nullptr)
{
    const auto prepareBegin = timingObservations ? juce::Time::getHighResolutionTicks() : 0;
    p.prepareToPlay(rate, 1024);
    const double prepareUs = timingObservations ? 1e6 * juce::Time::highResolutionTicksToSeconds(
        juce::Time::getHighResolutionTicks() - prepareBegin) : 0;
    std::vector<double> durations;
    if (timingObservations) durations.reserve(size_t(input.getNumSamples() / 256 + 1));
    Audio output(2, input.getNumSamples());
    output.clear();
    constexpr std::array<int, 8> sizes{1, 127, 509, 64, 1024, 3, 257, 31};
    Audio block(2, 1024);
    juce::MidiBuffer midi;
    int offset = 0;
    size_t which = 0;
    while (offset < input.getNumSamples())
    {
        const int count = std::min(timingObservations ? 256 : fixedChunks ? 1024 : sizes[which++ % sizes.size()], input.getNumSamples() - offset);
        for (int c = 0; c < 2; ++c)
            block.copyFrom(c, 0, input, c, offset, count);
        Audio view(block.getArrayOfWritePointers(), 2, count);
        const auto begin = timingObservations ? juce::Time::getHighResolutionTicks() : 0;
        p.processBlock(view, midi);
        if (timingObservations)
        {
            const auto end = juce::Time::getHighResolutionTicks();
            if (offset >= 2 * expectedFftSize(rate))
                durations.push_back(1e6 * juce::Time::highResolutionTicksToSeconds(end - begin));
        }
        for (int c = 0; c < 2; ++c)
            output.copyFrom(c, offset, block, c, 0, count);
        offset += count;
    }
    if (timingObservations && !durations.empty())
    {
        std::sort(durations.begin(), durations.end());
        auto* timing = new juce::DynamicObject();
        timing->setProperty("rate", rate); timing->setProperty("expectedFftSize", expectedFftSize(rate));
        timing->setProperty("blockSamples", 256); timing->setProperty("prepareMicroseconds", prepareUs);
        timing->setProperty("warmupSamples", 2 * expectedFftSize(rate));
        timing->setProperty("measuredCallbacks", int(durations.size()));
        timing->setProperty("medianMicroseconds", durations[durations.size() / 2]);
        timing->setProperty("observedP99Microseconds", durations[(durations.size() - 1) * 99 / 100]);
        timing->setProperty("observedMaximumMicroseconds", durations.back());
        timing->setProperty("nominalBlockMicroseconds", 256e6 / rate);
        timing->setProperty("prepared", p.isPrepared()); timingObservations->add(juce::var(timing));
    }
    return output;
}
double alignedError(const Audio &input, const Audio &output, int delay)
{
    double error = 0;
    for (int c = 0; c < 2; ++c)
        for (int n = 0; n < output.getNumSamples(); ++n)
        {
            const double expected = n >= delay ? input.getSample(c, n - delay) : 0;
            error = std::max(error, std::abs(output.getSample(c, n) - expected));
        }
    return error;
}
double amplitude(const Audio &b, int bin)
{
    const int count = 16 * SpectralProcessor::fftSize, start = b.getNumSamples() - count;
    double real = 0, imag = 0;
    for (int n = start; n < b.getNumSamples(); ++n)
    {
        const double phase = juce::MathConstants<double>::twoPi * bin * n / SpectralProcessor::fftSize;
        real += b.getSample(0, n) * std::cos(phase);
        imag += b.getSample(0, n) * std::sin(phase);
    }
    return 2 * std::hypot(real, imag) / count;
}
double amplitudeHz(const Audio& b, double hz, double rate, int count, int channel = 0)
{
    double real = 0, imag = 0;
    for (int n = b.getNumSamples() - count; n < b.getNumSamples(); ++n)
    {
        const double phase = juce::MathConstants<double>::twoPi * hz * n / rate;
        real += b.getSample(channel, n) * std::cos(phase);
        imag += b.getSample(channel, n) * std::sin(phase);
    }
    return 2 * std::hypot(real, imag) / count;
}
void configure(SpectralProcessor &p)
{
    p.setParameterPlain("depth", 1);
    p.setParameterPlain("maxCut", 6);
    p.setParameterPlain("selectivity", 6);
    p.setParameterPlain("attack", 5);
    p.setParameterPlain("release", 100);
    p.setParameterPlain("lowHz", 20);
    p.setParameterPlain("highHz", 20000);
}
juce::AudioParameterFloat *floatParameter(SpectralProcessor &p, const juce::String &id)
{
    for (auto *parameter : p.getParameters())
        if (auto *control = dynamic_cast<juce::AudioParameterFloat *>(parameter))
            if (control->paramID == id)
                return control;
    return nullptr;
}
double outputDifference(const Audio &a, const Audio &b)
{
    double error = 0;
    for (int c = 0; c < 2; ++c)
        for (int n = 0; n < a.getNumSamples(); ++n)
            error = std::max(error, double(std::abs(a.getSample(c, n) - b.getSample(c, n))));
    return error;
}
// Equal-amplitude, bin-centered separated sinusoids have Hann center power P,
// side power P/4 and no neighborhood energy above the processor's P*1e-10 floor.
// WOLA projects the steady tone with center/side weights 2/3, 1/6, 1/6.
// This predicts audible tone attenuation, independently of reduction telemetry.
double expectedBiasedToneCut(int bin, double rate, float bias, float maxCut)
{
    const int n = expectedFftSize(rate), activeBin = bin * n / 2048;
    double gain = 0;
    for (int offset = -1; offset <= 1; ++offset)
    {
        const double hz = (activeBin + offset) * rate / n;
        const double weight = std::clamp(std::pow(10.0, bias * std::log2(hz / 1000) / 20), .125, 8.0);
        const double excess = offset == 0 ? 100 : 100 - 10 * std::log10(4.0);
        const double cut = std::min(double(maxCut), .04 * (excess - 9) * weight);
        gain += (offset == 0 ? 2.0 / 3 : 1.0 / 6) * std::pow(10.0, -cut / 20);
    }
    return -20 * std::log10(gain);
}
// Independent focus oracle, including Hann centre/side reconstruction. Do not
// call the producer's sensitivity helper or read its reduction observations.
double expectedFocusedToneCut(int bin, double rate, double centre, double width, double sensitivity)
{
    const int n = expectedFftSize(rate), activeBin = bin * n / 2048;
    double gain = 0;
    for (int offset = -1; offset <= 1; ++offset)
    {
        const double hz = (activeBin + offset) * rate / n;
        const double distance = std::log2(hz / centre) / width;
        const double db = sensitivity * std::exp(-4. * std::log(2.) * distance * distance);
        const double weight = std::clamp(std::pow(10., db / 20.), .125, 8.);
        const double excess = offset == 0 ? 100. : 100. - 10. * std::log10(4.);
        const double cut = std::min(12., .04 * (excess - 9.) * weight);
        gain += (offset == 0 ? 2. / 3. : 1. / 6.) * std::pow(10., -cut / 20.);
    }
    return -20. * std::log10(gain);
}
void stereoLinkTests(const std::function<void(const juce::String&, bool, double, double)>& check,
                     juce::Array<juce::var>& observations)
{
    using Mode = SpectralProcessor::AnalysisMode;
    const auto tune = [](SpectralProcessor& p)
    {
        configure(p);
        bool valid = p.setParameterPlain("frequencyBias", 1.5f);
        valid = p.setParameterPlain("focusHz", 3000) && valid;
        valid = p.setParameterPlain("focusGainDb", 4) && valid;
        valid = p.setParameterPlain("protectEnabled", 1) && valid;
        // Raise High before Low: the default High=6000 correctly rejects an
        // attempted Low=8000. Silently retaining Low=2000 would protect the
        // very3000Hz centre whose unprotected attenuation this fixture tests.
        valid = p.setParameterPlain("protectHighHz", 10000) && valid;
        valid = p.setParameterPlain("protectLowHz", 8000) && valid;
        return valid && floatParameter(p,"protectLowHz")->get()==8000
            && floatParameter(p,"protectHighHz")->get()==10000;
    };
    for (const auto [mode, nfft, magic] : {std::tuple{Mode::standard,2048,uint8_t{0x39}},
         std::tuple{Mode::shortWindow,1024,uint8_t{0x41}},std::tuple{Mode::bassLong,8192,uint8_t{0x42}}})
    {
        const auto prefix = juce::String("Stereo link ") + juce::String(int(mode)) + ": ";
        auto independent = std::make_unique<SpectralProcessor>(mode);
        auto linked = std::make_unique<SpectralProcessor>(mode);
        auto monoLeft = std::make_unique<SpectralProcessor>(mode), monoRight = std::make_unique<SpectralProcessor>(mode);
        auto partial = std::make_unique<SpectralProcessor>(mode);
        bool tuned = true;
        for (auto* p : {independent.get(), linked.get(), monoLeft.get(), monoRight.get(), partial.get()}) tuned = tune(*p) && tuned;
        independent->setParameterPlain("stereoLink", 0); partial->setParameterPlain("stereoLink", 37.5f);
        // A narrow L resonance shares a frequency with a quiet, locally dense R
        // group. The R centre is not itself above its neighborhood threshold.
        Audio input(2,24*nfft), left(2,24*nfft), right(2,24*nfft);
        const int centre = nfft/16;
        for (int n = 0; n < input.getNumSamples(); ++n)
        {
            const double phase = juce::MathConstants<double>::twoPi*n/nfft;
            const float l = float(.1*std::sin(centre*phase));
            double r = 0;
            for (int bin = centre-16; bin <= centre+16; bin += 4) r += .007*std::sin(bin*phase+.37*(bin-centre));
            input.setSample(0,n,l); input.setSample(1,n,float(r));
            for (int c=0;c<2;++c) { left.setSample(c,n,l); right.setSample(c,n,float(r)); }
        }
        const auto actual = render(*independent,input,48000), old = render(*linked,input,48000);
        const auto expectedLeft = render(*monoLeft,left,48000), expectedRight = render(*monoRight,right,48000);
        const auto blended = render(*partial,input,48000);
        double monoError = 0;
        for (int n=0;n<input.getNumSamples();++n)
        {
            monoError = std::max(monoError,std::abs(double(actual.getSample(0,n))-expectedLeft.getSample(0,n)));
            monoError = std::max(monoError,std::abs(double(actual.getSample(1,n))-expectedRight.getSample(0,n)));
        }
        check(prefix+"zero link equals two independent mono references with bias focus and protection",tuned && monoError<2e-6,monoError,2e-6);
        const int count = 8*nfft; const double hz = 48000./16;
        const double inAmplitude = amplitudeHz(input,hz,48000,count,1);
        const auto change = [&](const Audio& audio) {return 20*std::log10(amplitudeHz(audio,hz,48000,count,1)/inAmplitude);};
        const double ownDb=change(actual),linkedDb=change(old),partialDb=change(blended);
        check(prefix+"independent R centre is preserved while shared L detection cuts it",std::abs(ownDb)<.04 && linkedDb< -5.9,ownDb,.04);
        // At these steady centre/side bins, shared target=6dB and R target=0.
        // 37.5% link therefore requests 2.25dB, before ASR and Hann synthesis.
        check(prefix+"partial link mixes cut targets in dB rather than audio or powers",std::abs(partialDb+2.25)<.04,partialDb+2.25,.04);
        const auto partitioned = render(*independent,input,48000,true);
        check(prefix+"independent callback partitions remain sample exact",outputDifference(actual,partitioned)==0,outputDifference(actual,partitioned),0);
        check(prefix+"all link choices retain measured declared and old PDC",independent->isPrepared() && linked->isPrepared()
            && partial->isPrepared() && independent->getLatencySamples()==nfft && linked->getLatencySamples()==nfft
            && partial->measuredLatencySamples()==nfft,independent->getLatencySamples(),nfft);
        auto* observation=new juce::DynamicObject(); observation->setProperty("mode",int(mode));
        observation->setProperty("setupValid",tuned);
        observation->setProperty("independentRightCentreDb",ownDb); observation->setProperty("linkedRightCentreDb",linkedDb);
        observation->setProperty("link37_5RightCentreDb",partialDb); observations.add(juce::var(observation));

        // Independent version bytes. The old16 fields remain in their exact
        // order; the last little-endian float is37.5, not a normalized fraction.
        std::array<uint8_t,72> golden{}; golden[0]=magic; golden[1]=0x50; golden[2]=0x52; golden[3]=0x53;
        const std::array<float,17> fields{.35f,3,9,15,180,200,12000,1,0,0,1000,1,0,0,2000,6000,37.5f};
        for (size_t field=0;field<fields.size();++field)
            for (int byte=0;byte<4;++byte) golden[4+4*field+size_t(byte)]=uint8_t(std::bit_cast<uint32_t>(fields[field])>>(8*byte));
        auto reader=std::make_unique<SpectralProcessor>(mode);
        reader->setStateInformation(golden.data(),int(golden.size()));
        juce::MemoryBlock saved; reader->getStateInformation(saved);
        const juce::MemoryBlock goldenBlock(golden.data(),golden.size());
        check(prefix+"72byte mode-bound link state matches independent fields exactly",reader->stateWasAccepted()
            && reader->stateSaveSucceeded() && saved==goldenBlock && floatParameter(*reader,"stereoLink")->get()==37.5f,0,0);
        bool rejects=true;
        for (uint32_t bits : {0xbf800000u,0x42ca0000u,0x7fc00000u,0x7f800000u})
        {
            auto invalid=golden;
            for (int byte=0;byte<4;++byte) invalid[68+size_t(byte)]=uint8_t(bits>>(8*byte));
            reader->setStateInformation(invalid.data(),int(invalid.size())); reader->getStateInformation(saved);
            rejects &= !reader->stateWasAccepted() && saved==goldenBlock;
        }
        reader->setStateInformation(golden.data(),71); reader->getStateInformation(saved);
        rejects &= !reader->stateWasAccepted() && saved==goldenBlock;
        auto wrongMode=golden; wrongMode[0]=magic==0x39?0x41:0x39;
        reader->setStateInformation(wrongMode.data(),int(wrongMode.size())); reader->getStateInformation(saved);
        rejects &= !reader->stateWasAccepted() && saved==goldenBlock;
        check(prefix+"invalid link truncation and wrong mode reject without partial adoption",rejects,0,0);
        bool oldReset=true;
        for (bool protectedState : {false,true})
        {
            auto legacy=std::make_unique<SpectralProcessor>(mode); legacy->setParameterPlain("protectEnabled",protectedState?1.f:0.f);
            juce::MemoryBlock bytes; legacy->getStateInformation(bytes);
            reader->setStateInformation(bytes.getData(),int(bytes.getSize())); reader->getStateInformation(saved);
            oldReset &= reader->stateWasAccepted() && floatParameter(*reader,"stereoLink")->get()==100 && saved==bytes;
            reader->setParameterPlain("stereoLink",37.5f);
        }
        check(prefix+"old base and protected states reset link100 and retain exact bytes",oldReset,0,0);

        if (mode==Mode::standard)
        {
            bool dynamicTuned = true;
            const auto dynamic = [&](bool fixed)
            {
                auto p=std::make_unique<SpectralProcessor>(); dynamicTuned = tune(*p) && dynamicTuned; p->prepareToPlay(48000,1024);
                Audio out(2,48*nfft), block(2,1024); juce::MidiBuffer midi; int offset=0;size_t packet=0;
                constexpr std::array<int,4> sizes{127,509,3,1024};
                while (offset<out.getNumSamples())
                {
                    if (offset==8*nfft) p->setParameterPlain("stereoLink",0);
                    if (offset==16*nfft) p->setParameterPlain("stereoLink",37.5f);
                    if (offset==24*nfft) p->setParameterPlain("stereoLink",100);
                    const int boundary=offset<8*nfft?8*nfft:offset<16*nfft?16*nfft:offset<24*nfft?24*nfft:48*nfft;
                    const int frames=std::min(fixed?256:sizes[packet++%sizes.size()],boundary-offset);
                    for(int c=0;c<2;++c) for(int n=0;n<frames;++n) block.setSample(c,n,input.getSample(c,(offset+n)%input.getNumSamples()));
                    Audio view(block.getArrayOfWritePointers(),2,frames);p->processBlock(view,midi);
                    for(int c=0;c<2;++c) out.copyFrom(c,offset,block,c,0,frames);
                    offset+=frames;
                }
                return out;
            };
            const auto moving=dynamic(false),fixed=dynamic(true);
            bool finite=true;double retained=0,returned=0;
            for(int c=0;c<2;++c) for(int n=0;n<moving.getNumSamples();++n)
            {
                finite &= std::isfinite(moving.getSample(c,n));
                if(n>=8*nfft && n<8*nfft+nfft/4) retained=std::max(retained,std::abs(double(moving.getSample(c,n))-old.getSample(c,n)));
                if(n>=47*nfft) returned=std::max(returned,std::abs(double(moving.getSample(c,n))-old.getSample(c,n%input.getNumSamples())));
            }
            check(prefix+"live unlink partial link and return are finite and callback partition exact",dynamicTuned && finite && outputDifference(moving,fixed)==0,outputDifference(moving,fixed),0);
            check(prefix+"first unlink retains already scheduled PCM without clearing histories",retained==0,retained,0);
            check(prefix+"return100 settles towards the existing shared result without resetting PDC",returned<2e-5,returned,2e-5);
            const auto& parameters=reader->getParameters();
            check(prefix+"link appends after all16 host parameters and validates plain percent",parameters.size()==17
                && parameters[16]==floatParameter(*reader,"stereoLink") && !reader->setParameterPlain("stereoLink",-1)
                && !reader->setParameterPlain("stereoLink",101) && !reader->setParameterPlain("stereoLink",std::numeric_limits<float>::quiet_NaN()),parameters.size(),17);
        }
    }
}
// Process one full FFT hop from the depth notification, before the rest
// of the panel is written. A transient target can persist in the WOLA tail
// even when the output of that particular hop is still the delayed input.
void spectralRecallTests(const std::function<void(const juce::String&, bool, double, double)>& check)
{
    struct DuringWrite final : juce::AudioProcessorParameter::Listener
    {
        std::function<void()> render;
        int calls = 0;
        void parameterValueChanged(int, float) override { ++calls; render(); }
        void parameterGestureChanged(int, bool) override {}
    };
    for (const auto mode : {SpectralProcessor::AnalysisMode::standard, SpectralProcessor::AnalysisMode::shortWindow,
                            SpectralProcessor::AnalysisMode::bassLong})
        for (const bool state : {false, true})
        {
            SpectralProcessor tested(mode), reference(mode);
            configure(tested);
            juce::MemoryBlock saved;
            tested.getStateInformation(saved);
            bool ok = tested.stateSaveSucceeded() && tested.selectTuningComparison(1);
            const int hop = SpectralProcessor::fftSizeForSampleRate(48000, mode) / 4;
            for (auto* p : {&tested, &reference})
            {
                configure(*p);
                p->setParameterPlain("depth", 0);
                p->setParameterPlain("maxCut", 1);
                p->prepareToPlay(48000, hop);
                ok &= p->isPrepared() && p->getLatencySamples() == 4 * hop;
            }
            // 750 Hz completes an integer number of cycles in all three hops.
            Audio tone(2, hop), a(2, hop), b(2, hop);
            for (int n = 0; n < hop; ++n)
            {
                const float x = float(.2 * std::sin(juce::MathConstants<double>::twoPi * 750 * n / 48000.));
                tone.setSample(0, n, x);
                tone.setSample(1, n, -.5f * x);
            }
            juce::MidiBuffer midi;
            double error = 0;
            DuringWrite listener;
            listener.render = [&]
            {
                a.makeCopyOf(tone);
                b.makeCopyOf(tone);
                tested.processBlock(a, midi);
                reference.processBlock(b, midi);
                error = std::max(error, outputDifference(a, b));
                for (int c = 0; c < 2; ++c)
                    for (int n = 0; n < hop; ++n)
                        ok &= std::isfinite(a.getSample(c, n)) && std::isfinite(b.getSample(c, n));
            };
            for (int n = 0; n < 12; ++n) listener.render();
            auto* depth = floatParameter(tested, "depth");
            if (depth) depth->addListener(&listener);
            if (state)
            {
                tested.setStateInformation(saved.getData(), int(saved.getSize()));
                ok &= tested.stateWasAccepted();
            }
            else ok &= tested.selectTuningComparison(0);
            if (depth) depth->removeListener(&listener);
            ok &= listener.calls == 1 && tested.maximumObservedCutDb() == 0;
            reference.setStateInformation(saved.getData(), int(saved.getSize()));
            for (int n = 0; n < 24; ++n) listener.render();
            check(tested.getName() + (state ? " state" : " A/B") + " keeps complete targets across an overlapping hop",
                  ok && reference.stateWasAccepted() && reference.maximumObservedCutDb() > 5.9f && error == 0,
                  error, 0);
        }
}
void liveZeroDepthReleaseTests(const std::function<void(const juce::String&, bool, double, double)>& check)
{
    using Mode = SpectralProcessor::AnalysisMode;
    constexpr double rate = 48000, frequency = 750, releaseMs = 100;
    for (const auto mode : {Mode::standard, Mode::shortWindow, Mode::bassLong})
        for (const float link : {100.0f, 0.0f})
        {
            SpectralProcessor effect(mode);
            configure(effect);
            effect.setParameterPlain("stereoLink", link);
            const int hop = SpectralProcessor::fftSizeForSampleRate(rate, mode) / 4;
            effect.prepareToPlay(rate, hop);
            Audio block(2, hop);
            juce::MidiBuffer midi;
            const auto currentCut = [&]
            {
                const auto display = effect.reductionDisplay();
                return *std::max_element(display.cutDb.begin(), display.cutDb.end());
            };
            const auto processTone = [&]
            {
                double inputEnergy = 0;
                double outputCorrelation = 0;
                for (int n = 0; n < hop; ++n)
                {
                    const auto position = juce::MathConstants<double>::twoPi * frequency * n / rate;
                    const auto sample = float(.2 * std::sin(position));
                    block.setSample(0, n, sample);
                    block.setSample(1, n, -sample);
                    inputEnergy += double(sample) * sample;
                }
                effect.processBlock(block, midi);
                for (int n = 0; n < hop; ++n)
                {
                    const auto position = juce::MathConstants<double>::twoPi * frequency * n / rate;
                    const auto sample = float(.2 * std::sin(position));
                    outputCorrelation += double(block.getSample(0, n)) * sample;
                }
                return 20 * std::log10(std::abs(outputCorrelation) / inputEnergy);
            };
            double previous = 0;
            for (int n = 0; n < 80; ++n) previous = processTone();
            const float priorCut = currentCut();
            const double priorGain = previous;
            effect.setParameterPlain("depth", 0);
            double worstGainStepDb = 0;
            float firstCut = 0;
            for (int n = 0; n < 1 + int(2 * rate / hop); ++n)
            {
                const double next = processTone();
                if (n == 0) firstCut = currentCut();
                worstGainStepDb = std::max(worstGainStepDb, std::abs(next - previous));
                previous = next;
            }
            const auto label = effect.getName() + juce::String(link == 100.f ? " linked" : " independent");
            const double coefficient = std::exp(-hop / (rate * releaseMs * .001));
            const double firstCutError = std::abs(firstCut - coefficient * priorCut);
            check(label + " zero depth releases existing cut at the configured rate",
                  effect.isPrepared() && priorCut > 5.9f && firstCutError < 2e-5,
                  firstCutError, 2e-5);
            const double maxGainStepDb = priorCut * (1 - coefficient) + .03;
            check(label + " zero depth bounds step size in the rendered tone",
                  std::isfinite(worstGainStepDb) && worstGainStepDb <= maxGainStepDb,
                  worstGainStepDb, maxGainStepDb);
            check(label + " completed release restores unity without changing latency",
                  currentCut() == 0.f && std::abs(previous) < 1e-5 && effect.getLatencySamples() == 4 * hop,
                  std::abs(previous), 1e-5);
            const auto frames = effect.reductionDisplay().frames;
            for (int n = 0; n < 8; ++n) previous = processTone();
            const bool idleFramesPreserved = effect.reductionDisplay().frames == frames + 8
                && currentCut() == 0.f && std::abs(previous) < 1e-5;
            effect.setParameterPlain("depth", 1);
            double worstReentryStepDb = 0;
            for (int n = 0; n < 80; ++n)
            {
                const double next = processTone();
                worstReentryStepDb = std::max(worstReentryStepDb, std::abs(next - previous));
                previous = next;
            }
            const double attack = std::exp(-hop / (rate * .005));
            const double allowedReentryStepDb = priorCut * (1 - attack) + .03;
            check(label + " neutral windows preserve frame timing and re-enter suppression smoothly",
                  idleFramesPreserved && std::isfinite(worstReentryStepDb) && worstReentryStepDb <= allowedReentryStepDb
                  && std::abs(previous - priorGain) < 1e-5 && effect.getLatencySamples() == 4 * hop,
                  worstReentryStepDb, allowedReentryStepDb);
        }
}

void resetTests(const std::function<void(const juce::String&, bool, double, double)>& check)
{
    using Mode = SpectralProcessor::AnalysisMode;
    // Deliberately does not prepare or reset: these calls must cross the reset
    // boundary on the same instance, unlike the existing render() helper.
    const auto processPrepared = [](SpectralProcessor& processor, const Audio& input)
    {
        Audio output(2, input.getNumSamples()), block(2, 256);
        juce::MidiBuffer midi;
        for (int offset = 0; offset < input.getNumSamples(); offset += 256)
        {
            const int frames = std::min(256, input.getNumSamples() - offset);
            for (int c = 0; c < 2; ++c) block.copyFrom(c, 0, input, c, offset, frames);
            Audio view(block.getArrayOfWritePointers(), 2, frames);
            processor.processBlock(view, midi);
            for (int c = 0; c < 2; ++c) output.copyFrom(c, offset, block, c, 0, frames);
        }
        return output;
    };
    for (const auto [mode, nfft] : {std::pair{Mode::standard, 2048},
         std::pair{Mode::shortWindow, 1024}, std::pair{Mode::bassLong, 8192}})
    {
        const auto prefix = juce::String("Reset ") + juce::String(int(mode)) + ": ";
        SpectralProcessor dry(mode);
        dry.reset(); // Safe before preparation; reset must not make it ready.
        bool lifecycle = !dry.isPrepared();
        const bool dryTuned = dry.setParameterPlain("mix", 0) && dry.setParameterPlain("delta", 0);
        dry.prepareToPlay(48000, 256);
        lifecycle &= dry.isPrepared() && dry.getLatencySamples() == nfft;
        Audio impulse(2, 1);
        impulse.setSample(0, 0, .5f); impulse.setSample(1, 0, -.5f);
        processPrepared(dry, impulse);
        dry.reset();
        lifecycle &= dry.isPrepared() && dry.getLatencySamples() == nfft
            && dry.measuredLatencySamples() == nfft;
        Audio zeros(2, nfft); zeros.clear();
        const auto cleared = processPrepared(dry, zeros);
        double peak = 0;
        bool finite = true;
        for (int c = 0; c < 2; ++c) for (int n = 0; n < nfft; ++n)
        {
            finite &= std::isfinite(cleared.getSample(c, n));
            peak = std::max(peak, std::abs(double(cleared.getSample(c, n))));
        }
        dry.releaseResources(); dry.reset();
        lifecycle &= !dry.isPrepared();
        check(prefix + "clears the pending dry sample and preserves prepared or released status",
            dryTuned && lifecycle && finite && peak == 0, peak, 0);

        SpectralProcessor reused(mode), fresh(mode);
        configure(reused); configure(fresh);
        bool tuned = reused.setParameterPlain("stereoLink", 37.5f)
            && fresh.setParameterPlain("stereoLink", 37.5f);
        reused.prepareToPlay(48000, 256);
        Audio warm(2, 2 * nfft + 137);
        for (int n = 0; n < warm.getNumSamples(); ++n)
        {
            warm.setSample(0, n, float(.15 * std::sin(juce::MathConstants<double>::twoPi * n / 16)));
            warm.setSample(1, n, float(.07 * std::sin(juce::MathConstants<double>::twoPi * n / 31 + .37)));
        }
        processPrepared(reused, warm);
        for (auto* processor : {&reused, &fresh})
            tuned = processor->setParameterPlain("mix", .25f)
                && processor->setParameterPlain("delta", 1) && tuned;
        // Both 20 ms ramps are still in flight after 137 of 960 samples.
        Audio duringRamp(2, 137);
        for (int c = 0; c < 2; ++c) duringRamp.copyFrom(c, 0, warm, c, 0, 137);
        processPrepared(reused, duringRamp);
        juce::MemoryBlock before, after;
        reused.getStateInformation(before);
        reused.reset();
        reused.getStateInformation(after);
        fresh.prepareToPlay(48000, 256);
        Audio probe(2, 4 * nfft + 321); probe.clear();
        for (int n = 0; n < nfft + 91; ++n)
        {
            probe.setSample(0, n, float(.11 * std::sin(juce::MathConstants<double>::twoPi * n / 19 + .23)));
            probe.setSample(1, n, float(.08 * std::sin(juce::MathConstants<double>::twoPi * n / 37 + .61)));
        }
        const auto actual = processPrepared(reused, probe), expected = processPrepared(fresh, probe);
        double error = 0;
        bool exact = true;
        finite = true;
        for (int c = 0; c < 2; ++c) for (int n = 0; n < probe.getNumSamples(); ++n)
        {
            const float a = actual.getSample(c, n), b = expected.getSample(c, n);
            finite &= std::isfinite(a) && std::isfinite(b);
            exact &= std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b);
            error = std::max(error, std::abs(double(a) - b));
        }
        check(prefix + "matches fresh prepared PCM after active history and pending Mix Delta ramps",
            tuned && reused.isPrepared() && fresh.isPrepared() && reused.getLatencySamples() == nfft
                && fresh.getLatencySamples() == nfft && reused.stateSaveSucceeded() && before == after
                && finite && exact, error, 0);
    }
}
} // namespace
juce::var runSpectralTests()
{
    juce::Array<juce::var> cases;
    juce::Array<juce::var> supersededObservations;
    juce::Array<juce::var> harmonicObservations, rateTimingObservations;
    std::array<double, 4> familyCuts{};
    int failed = 0;
    auto check = [&](const juce::String &name, bool passed, double metric, double limit)
    {
        auto *item = new juce::DynamicObject();
        item->setProperty("name", name);
        item->setProperty("passed", passed);
        item->setProperty("metric", metric);
        item->setProperty("limit", limit);
        cases.add(juce::var(item));
        if (!passed)
            ++failed;
    };
    spectralRecallTests(check);
    liveZeroDepthReleaseTests(check);
    for (const auto mode : {SpectralProcessor::AnalysisMode::standard, SpectralProcessor::AnalysisMode::shortWindow,
                            SpectralProcessor::AnalysisMode::bassLong})
    {
        SpectralProcessor effect(mode), reference(mode);
        effect.prepareToPlay(48000, 256); reference.prepareToPlay(48000, 256);
        const auto label = effect.getName() + " tuning A/B: ";
        juce::MemoryBlock a, actual, b;
        effect.getStateInformation(a);
        check(label + "initialization and copy preserve legacy state bytes", effect.tuningComparisonSelection() == 0
            && effect.copyTuningComparison(), 0, 0);
        effect.getStateInformation(actual);
        check(label + "no hidden serialized comparison state", actual == a, 0, 0);
        bool selected = effect.selectTuningComparison(1);
        for (const auto& entry : {std::pair{"depth", .72f}, {"maxCut", 6.f}, {"selectivity", 12.f},
             {"attack",50.f}, {"release",500.f}, {"lowHz",300.f}, {"highHz",16000.f},
             {"frequencyBias",2.f}, {"focusHz",2200.f}, {"focusWidthOct",2.f}, {"focusGainDb",4.f},
             {"protectLowHz",1000.f}, {"protectHighHz",4000.f}, {"protectEnabled",1.f}, {"stereoLink",37.5f}})
            selected &= effect.setParameterPlain(entry.first, entry.second);
        effect.getStateInformation(b);
        selected &= effect.selectTuningComparison(0); effect.getStateInformation(actual);
        check(label + "complete tuning A restored exactly", selected && actual == a, 0, 0);
        selected = effect.selectTuningComparison(1); effect.getStateInformation(actual);
        check(label + "complete tuning B restored exactly", selected && actual == b && b != a, 0, 0);
        effect.setParameterPlain("mix", .67f); effect.setParameterPlain("delta", 1.f);
        selected = effect.selectTuningComparison(0);
        SpectralProcessor expected(mode); expected.setParameterPlain("mix", .67f); expected.setParameterPlain("delta", 1.f);
        juce::MemoryBlock expectedState; expected.getStateInformation(expectedState); effect.getStateInformation(actual);
        check(label + "monitor Mix and Delta are independent of A/B", selected && actual == expectedState, 0, 0);
        for (auto* parameter : effect.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter))
            {
                if (ranged->getParameterID() == "lowHz") ranged->setValueNotifyingHost(ranged->convertTo0to1(4000));
                if (ranged->getParameterID() == "highHz") ranged->setValueNotifyingHost(ranged->convertTo0to1(1000));
            }
        const bool rejected = !effect.selectTuningComparison(1) && !effect.copyTuningComparison()
            && !effect.selectTuningComparison(-1) && !effect.selectTuningComparison(2) && effect.tuningComparisonSelection() == 0;
        check(label + "invalid range rejects whole operation", rejected, 0, 0);
        effect.setStateInformation(b.getData(), int(b.getSize()));
        check(label + "successful session restore resets ephemeral banks", effect.stateWasAccepted() && effect.tuningComparisonSelection() == 0, 0, 0);
        effect.setStateInformation(a.getData(), int(a.getSize()));
        effect.selectTuningComparison(1); effect.setParameterPlain("depth", .7f); effect.setParameterPlain("maxCut",1.5f);
        effect.selectTuningComparison(0);
        juce::MidiBuffer midi;
        bool exact = true;
        for (int chunk = 0; chunk < 96; ++chunk)
        {
            Audio first(2, 256), second(2, 256);
            for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
            {
                const float sample = .2f * std::sin(float((chunk * 256 + n) * (c ? .141 : .131)));
                first.setSample(c,n,sample); second.setSample(c,n,sample);
            }
            if (chunk == 48)
            {
                exact &= effect.selectTuningComparison(1);
                reference.setParameterPlain("depth", .7f); reference.setParameterPlain("maxCut",1.5f);
            }
            effect.processBlock(first, midi); reference.processBlock(second, midi);
            for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n) exact &= first.getSample(c,n) == second.getSample(c,n);
        }
        check(label + "changed tuning switch matches live reference parameter writes without history reset", exact && effect.getLatencySamples() == reference.getLatencySamples(), 0, 0);
    }
    // A distinct opt-in long-window machine; old modes and state remain separate.
    for (auto [bassRate, bassSize] : {std::pair{44100.,8192}, std::pair{48000.,8192},
        std::pair{88200.,16384}, std::pair{96000.,16384}, std::pair{176400.,32768}, std::pair{192000.,32768}})
    {
        SpectralProcessor bass(SpectralProcessor::AnalysisMode::bassLong);
        check("Bass FFT and defaults " + juce::String(bassRate),
            SpectralProcessor::fftSizeForSampleRate(bassRate,bass.mode())==bassSize
            && floatParameter(bass,"lowHz")->get()==20 && floatParameter(bass,"highHz")->get()==1000, 0, 0);
        bass.setParameterPlain("depth",0);
        Audio neutralInput(2,4*bassSize);
        std::mt19937 random(350); std::uniform_real_distribution<float> noise(-.1f,.1f);
        for(int n=0;n<neutralInput.getNumSamples();++n)
            for(int c=0;c<2;++c) neutralInput.setSample(c,n,noise(random));
        const auto neutralOutput=render(bass,neutralInput,bassRate);
        const double error=alignedError(neutralInput,neutralOutput,bassSize);
        check("Bass actual neutral reconstruction and PDC " + juce::String(bassRate),
            bass.isPrepared() && bass.getLatencySamples()==bassSize && error<1e-5,error,1e-5);
        juce::MemoryBlock saved; bass.getStateInformation(saved);
        SpectralProcessor recalled(SpectralProcessor::AnalysisMode::bassLong);
        recalled.setStateInformation(saved.getData(),int(saved.getSize()));
        juce::MemoryBlock again; recalled.getStateInformation(again);
        check("Bass exclusive state recalls exact values " + juce::String(bassRate),
            saved.getSize()==56 && recalled.stateWasAccepted() && saved==again,0,0);
        SpectralProcessor old,shortMode(SpectralProcessor::AnalysisMode::shortWindow);
        juce::MemoryBlock oldState,shortState;old.getStateInformation(oldState);shortMode.getStateInformation(shortState);
        old.setStateInformation(saved.getData(),int(saved.getSize()));shortMode.setStateInformation(saved.getData(),int(saved.getSize()));
        recalled.setStateInformation(oldState.getData(),int(oldState.getSize()));
        const bool rejectsOld=!recalled.stateWasAccepted();
        recalled.setStateInformation(shortState.getData(),int(shortState.getSize()));
        recalled.getStateInformation(again);
        check("Bass and existing modes reject cross-mode state without changing it " + juce::String(bassRate),
            rejectsOld && !recalled.stateWasAccepted() && !old.stateWasAccepted() && !shortMode.stateWasAccepted() && again==saved,0,0);
    }
    for (auto [rate, size] : {std::pair{8000., 2048}, std::pair{44100., 2048}, std::pair{48000., 2048},
        std::pair{88200., 4096}, std::pair{96000., 4096}, std::pair{176400., 8192},
        std::pair{192000., 8192}, std::pair{384000., 16384}})
        check(juce::String(rate, 0) + "Hz FFT selection matches independent numeric expectation",
            SpectralProcessor::fftSizeForSampleRate(rate) == size,
            SpectralProcessor::fftSizeForSampleRate(rate), size);
    check("FFT selection rejects nonfinite and out-of-domain preparation rates",
        SpectralProcessor::fftSizeForSampleRate(7999) == 0 && SpectralProcessor::fftSizeForSampleRate(384001) == 0
        && SpectralProcessor::fftSizeForSampleRate(std::numeric_limits<double>::infinity()) == 0
        && SpectralProcessor::fftSizeForSampleRate(std::numeric_limits<double>::quiet_NaN()) == 0, 0, 0);
    for (double rate : {44100.0, 48000.0, 96000.0})
    {
        const auto prefix = juce::String((int)rate) + " Hz: ";
        Audio impulse(2, 4 * expectedFftSize(rate));
        impulse.clear();
        impulse.setSample(0, 0, 1);
        impulse.setSample(1, 0, -1);
        auto neutral = std::make_unique<SpectralProcessor>();
        neutral->setParameterPlain("depth", 0);
        auto impulseOut = render(*neutral, impulse, rate);
        int measured = 0;
        float peak = 0;
        for (int n = 0; n < impulseOut.getNumSamples(); ++n)
            if (std::abs(impulseOut.getSample(0, n)) > peak)
            {
                peak = std::abs(impulseOut.getSample(0, n));
                measured = n;
            }
        check(prefix + "measured impulse latency equals reported latency",
              neutral->isPrepared() && measured == neutral->getLatencySamples() &&
                  measured == neutral->measuredLatencySamples(),
              measured, neutral->getLatencySamples());
        const double impulseError = alignedError(impulse, impulseOut, measured);
        check(prefix + "depth zero impulse aligned null", impulseError <= 0.00001, impulseError, 0.00001);
        Audio random(2, 24001);
        std::mt19937 generator(0x53465231u);
        std::uniform_real_distribution<float> distribution(-.25f, .25f);
        for (int n = 0; n < random.getNumSamples(); ++n)
            for (int c = 0; c < 2; ++c)
                random.setSample(c, n, distribution(generator));
        auto randomOut = render(*neutral, random, rate);
        const auto nullError = alignedError(random, randomOut, measured);
        check(prefix + "depth zero random unequal-block aligned null", nullError <= 0.00001, nullError,
              0.00001);
        double squaredResidual = 0;
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < random.getNumSamples(); ++n)
            {
                const double expected = n >= measured ? random.getSample(c, n - measured) : 0;
                const double residual = randomOut.getSample(c, n) - expected;
                squaredResidual += residual * residual;
            }
        const double rmsResidual = std::sqrt(squaredResidual / (2 * random.getNumSamples()));
        check(prefix + "depth zero random RMS residual", rmsResidual <= 1e-6, rmsResidual, 1e-6);
        auto dry = std::make_unique<SpectralProcessor>();
        configure(*dry);
        dry->setParameterPlain("mix", 0);
        auto dryOut = render(*dry, random, rate);
        const auto dryError = alignedError(random, dryOut, dry->getLatencySamples());
        check(prefix + "mix zero exact delayed identity", dryError == 0, dryError, 0);
        Audio stimulus(2, 65536);
        for (int n = 0; n < stimulus.getNumSamples(); ++n)
        {
            double value =
                .2 * std::sin(juce::MathConstants<double>::twoPi * 64 * n / SpectralProcessor::fftSize) +
                .006 * std::sin(juce::MathConstants<double>::twoPi * 74 * n / SpectralProcessor::fftSize);
            for (int k = 48; k <= 80; ++k)
                if (std::abs(k - 64) > 2 && std::abs(k - 74) > 2)
                    value += .0015 * std::sin(juce::MathConstants<double>::twoPi * k * n /
                                                  SpectralProcessor::fftSize +
                                              k * .618);
            stimulus.setSample(0, n, (float)value);
            stimulus.setSample(1, n, (float)-value);
        }
        auto processed = std::make_unique<SpectralProcessor>();
        configure(*processed);
        auto out = render(*processed, stimulus, rate);
        double polarityError = 0;
        for (int n = 0; n < out.getNumSamples(); ++n)
            polarityError =
                std::max(polarityError, (double)std::abs(out.getSample(0, n) + out.getSample(1, n)));
        const double resonanceDb =
            20 * std::log10(std::max(1e-15, amplitude(out, 64)) / amplitude(stimulus, 64));
        const double neighborDb =
            20 * std::log10(std::max(1e-15, amplitude(out, 74)) / amplitude(stimulus, 74));
        check(prefix + "opposite-polarity stereo remains linked", polarityError < 0.00002, polarityError,
              0.00002);
        check(prefix + "explicit narrow resonance attenuated at least 2 dB", resonanceDb < -2, resonanceDb,
              -2);
        if (rate <= 48000)
            check(prefix + "nearby quieter tone preserved within 1 dB", std::abs(neighborDb) < 1, neighborDb, 1);
        else
        {
            // Retain the original PCM measurement. Its 468.75 Hz separation
            // lies outside the corrected +/-375 Hz neighborhood at 96 kHz.
            // The old preservation assertion is superseded, not counted as a pass.
            auto* observation = new juce::DynamicObject();
            observation->setProperty("name", prefix + "original nearby quieter tone preservation");
            observation->setProperty("rate", rate);
            observation->setProperty("resonanceHz", 3000);
            observation->setProperty("quieterToneHz", 3468.75);
            observation->setProperty("measuredQuieterToneDb", neighborDb);
            observation->setProperty("formerAbsoluteDbLimit", 1);
            observation->setProperty("formerAssertionSatisfied", std::abs(neighborDb) < 1);
            observation->setProperty("applicable", false);
            observation->setProperty("reason", "Original 2048-bin neighborhood changed physical width at 96k; retained observation, not a passing check.");
            supersededObservations.add(juce::var(observation));
        }
        check(prefix + "steady resonance does not exceed 6 dB cut", resonanceDb >= -6.1, resonanceDb, -6.1);
        check(prefix + "all internal bin gains respect cut ceiling",
              processed->maximumObservedCutDb() <= 6.00001f, processed->maximumObservedCutDb(), 6.00001);
        Audio silence(2, 10007);
        silence.clear();
        auto silent = std::make_unique<SpectralProcessor>();
        configure(*silent);
        auto silenceOut = render(*silent, silence, rate);
        const auto noise = silenceOut.getMagnitude(0, silenceOut.getNumSamples());
        check(prefix + "silence produces exactly zero", noise == 0, noise, 0);
        auto delta = std::make_unique<SpectralProcessor>();
        configure(*delta);
        delta->setParameterPlain("delta", 1);
        auto removed = render(*delta, stimulus, rate);
        double deltaError = 0;
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < out.getNumSamples(); ++n)
            {
                const float original = n >= measured ? stimulus.getSample(c, n - measured) : 0;
                deltaError = std::max(
                    deltaError, (double)std::abs(original - out.getSample(c, n) - removed.getSample(c, n)));
            }
        check(prefix + "delta equals delayed input minus wet", deltaError < 0.00002, deltaError, 0.00002);
        juce::MemoryBlock state;
        processed->getStateInformation(state);
        auto restored = std::make_unique<SpectralProcessor>();
        restored->setStateInformation(state.getData(), (int)state.getSize());
        auto recalled = render(*restored, stimulus, rate);
        double recallError = 0;
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < out.getNumSamples(); ++n)
                recallError =
                    std::max(recallError, (double)std::abs(out.getSample(c, n) - recalled.getSample(c, n)));
        check(prefix + "fresh-instance state produces identical output",
              restored->stateWasAccepted() && recallError == 0, recallError, 0);
        juce::MemoryBlock before;
        restored->getStateInformation(before);
        auto damaged = state;
        const float nan = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(static_cast<char *>(damaged.getData()) + sizeof(uint32_t), &nan, sizeof(nan));
        restored->setStateInformation(damaged.getData(), (int)damaged.getSize());
        juce::MemoryBlock after;
        restored->getStateInformation(after);
        check(prefix + "invalid state rejected atomically", !restored->stateWasAccepted() && before == after,
              restored->stateWasAccepted() ? 1 : 0, 0);
    }
    // Independent bytes, not generated by the production codec or native-memory copying.
    constexpr std::array<uint8_t, 40> golden{
        0x31, 0x50, 0x52, 0x53, // SRP1 magic, little endian
        0x00, 0x00, 0x00, 0x3f, // depth .5
        0x00, 0x00, 0xc0, 0x40, // maxCut 6
        0x00, 0x00, 0x10, 0x41, // selectivity 9
        0x00, 0x00, 0x80, 0x41, // attack 16
        0x00, 0x00, 0x00, 0x43, // release 128
        0x00, 0x00, 0x80, 0x43, // lowHz 256
        0x00, 0x00, 0x80, 0x46, // highHz 16384
        0x00, 0x00, 0x80, 0x3e, // mix .25
        0x00, 0x00, 0x80, 0x3f  // delta 1
    };
    constexpr std::array<const char *, 8> goldenIds{
        "depth", "maxCut", "selectivity", "attack", "release", "lowHz", "highHz", "mix"};
    constexpr std::array<float, 8> goldenValues{.5f, 6, 9, 16, 128, 256, 16384, .25f};
    const juce::MemoryBlock goldenState(golden.data(), golden.size());
    auto encoded = std::make_unique<SpectralProcessor>();
    bool configured = true;
    for (size_t n = 0; n < goldenIds.size(); ++n)
        configured = encoded->setParameterPlain(goldenIds[n], goldenValues[n]) && configured;
    configured = encoded->setParameterPlain("delta", 1) && configured;
    juce::MemoryBlock saved;
    encoded->getStateInformation(saved);
    check("SRP1 encoder matches fixed little-endian golden bytes",
          configured && encoded->stateSaveSucceeded() && saved == goldenState, double(saved.getSize()), 40);
    auto decoded = std::make_unique<SpectralProcessor>();
    decoded->setStateInformation(golden.data(), (int)golden.size());
    bool decodedValues = decoded->stateWasAccepted();
    for (size_t n = 0; n < goldenIds.size(); ++n)
    {
        const auto *control = floatParameter(*decoded, goldenIds[n]);
        decodedValues = control && control->get() == goldenValues[n] && decodedValues;
    }
    juce::AudioParameterBool *deltaParameter = nullptr;
    for (auto *parameter : decoded->getParameters())
        if (auto *control = dynamic_cast<juce::AudioParameterBool *>(parameter))
            if (control->paramID == "delta") deltaParameter = control;
    decodedValues = deltaParameter && deltaParameter->get() && decodedValues;
    check("SRP1 decoder reads independent golden controls", decodedValues, decodedValues ? 0 : 1, 0);
    auto rejectAtomically = [&](const juce::String &name, const void *data, int size)
    {
        juce::MemoryBlock before, after;
        decoded->getStateInformation(before);
        decoded->setStateInformation(data, size);
        decoded->getStateInformation(after);
        check(name, !decoded->stateWasAccepted() && decoded->stateSaveSucceeded() && before == after,
              decoded->stateWasAccepted() ? 1 : 0, 0);
    };
    auto bad = golden;
    bad[0] ^= 1;
    rejectAtomically("SRP1 bad magic rejected atomically", bad.data(), (int)bad.size());
    rejectAtomically("SRP1 short state rejected atomically", golden.data(), 39);
    rejectAtomically("SRP1 long state rejected atomically", golden.data(), 41);
    rejectAtomically("SRP1 empty state rejected atomically", nullptr, 0);
    rejectAtomically("SRP1 nonnull empty state rejected atomically", golden.data(), 0);
    rejectAtomically("SRP1 null payload rejected atomically", nullptr, 40);
    bad = golden;
    bad[6] = 0xc0;
    bad[7] = 0x7f;
    rejectAtomically("SRP1 fixed-byte NaN rejected atomically", bad.data(), (int)bad.size());
    bad[6] = 0x80;
    rejectAtomically("SRP1 fixed-byte infinity rejected atomically", bad.data(), (int)bad.size());
    bad = golden;
    bad[7] = 0x40; // depth 2, outside the range
    rejectAtomically("SRP1 out-of-range control rejected atomically", bad.data(), (int)bad.size());
    bad = golden;
    bad[26] = bad[30] = 0x80;
    bad[27] = bad[31] = 0x45; // both frequencies 4096, individually in range
    rejectAtomically("SRP1 equal frequency pair rejected atomically", bad.data(), (int)bad.size());
    bad[30] = 0; // highHz 2048, below lowHz 4096
    rejectAtomically("SRP1 reversed frequency pair rejected atomically", bad.data(), (int)bad.size());
    bad = golden;
    bad[38] = 0; // delta .5
    rejectAtomically("SRP1 nonboolean delta rejected atomically", bad.data(), (int)bad.size());

    const auto *biasParameter = floatParameter(*decoded, "frequencyBias");
    check("frequency bias appended after unchanged legacy parameter indices",
          decoded->getParameters().size() == 17 && decoded->getParameters()[8] == deltaParameter &&
              decoded->getParameters()[9] == biasParameter && biasParameter && biasParameter->get() == 0,
          double(decoded->getParameters().size()), 17);
    std::array<uint8_t, 44> biasedGolden{};
    std::copy(golden.begin(), golden.end(), biasedGolden.begin());
    biasedGolden[0] = 0x32;
    biasedGolden[42] = biasedGolden[43] = 0x40; // bias +3, LE float32
    decoded->setStateInformation(biasedGolden.data(), int(biasedGolden.size()));
    juce::MemoryBlock biasedSaved;
    decoded->getStateInformation(biasedSaved);
    check("SRP2 fixed appended bias decodes and re-encodes exactly",
          decoded->stateWasAccepted() && decoded->stateSaveSucceeded() && biasParameter &&
              biasParameter->get() == 3 && biasedSaved == juce::MemoryBlock(biasedGolden.data(), biasedGolden.size()),
          double(biasedSaved.getSize()), 44);
    auto badBias = biasedGolden;
    for (uint32_t invalid : {0x7fc00000u, 0x7f800000u, 0x40e00000u, 0xc0e00000u})
    {
        for (int byte = 0; byte < 4; ++byte)
            badBias[size_t(40 + byte)] = uint8_t(invalid >> (8 * byte));
        rejectAtomically("SRP2 invalid bias rejected atomically " + juce::String::toHexString(int64_t(invalid)),
                         badBias.data(), int(badBias.size()));
    }
    badBias = biasedGolden;
    badBias[7] = 0x40; // legacy depth 2 remains invalid in SRP2
    rejectAtomically("SRP2 invalid legacy control rejected atomically", badBias.data(), int(badBias.size()));
    rejectAtomically("SRP2 truncated extension rejected atomically", biasedGolden.data(), 40);
    badBias = biasedGolden;
    badBias[0] = 0x31;
    rejectAtomically("SRP1 magic with SRP2 length rejected atomically", badBias.data(), int(badBias.size()));
    decoded->setStateInformation(golden.data(), int(golden.size()));
    decoded->getStateInformation(biasedSaved);
    check("legacy SRP1 recall clears a prior nonzero bias and retains exact bytes",
          decoded->stateWasAccepted() && biasParameter && biasParameter->get() == 0 && biasedSaved == goldenState,
          biasParameter ? biasParameter->get() : 99, 0);

    std::array<uint8_t, 56> focusGolden{};
    std::copy(biasedGolden.begin(), biasedGolden.end(), focusGolden.begin()); focusGolden[0] = 0x33;
    auto putFloat = [](auto& bytes, int start, float value)
    {
        const auto bits = std::bit_cast<uint32_t>(value);
        for (int n = 0; n < 4; ++n) bytes[size_t(start + n)] = uint8_t(bits >> (8 * n));
    };
    putFloat(focusGolden, 44, 3000); putFloat(focusGolden, 48, 1.5f); putFloat(focusGolden, 52, 6);
    decoded->setStateInformation(focusGolden.data(), int(focusGolden.size())); decoded->getStateInformation(saved);
    check("SRP3 independent golden focus tuple re-encodes exactly", decoded->stateWasAccepted()
        && decoded->stateSaveSucceeded() && saved == juce::MemoryBlock(focusGolden.data(), focusGolden.size()),
        double(saved.getSize()), 56);
    for (auto [offset, value] : {std::pair{44, 0.f}, std::pair{44, 20001.f}, std::pair{48, 0.f},
        std::pair{48, 4.1f}, std::pair{52, 12.1f}, std::pair{52, std::numeric_limits<float>::quiet_NaN()}})
    {
        auto invalid = focusGolden; putFloat(invalid, offset, value);
        rejectAtomically("SRP3 invalid focus field rejects atomically at " + juce::String(offset) + " / " + juce::String(value),
            invalid.data(), int(invalid.size()));
    }
    rejectAtomically("SRP3 truncation rejects atomically", focusGolden.data(), 55);
    decoded->setStateInformation(biasedGolden.data(), int(biasedGolden.size())); decoded->getStateInformation(saved);
    check("SRP2 resets all prior focus controls and preserves old bytes", decoded->stateWasAccepted()
        && floatParameter(*decoded, "focusHz")->get() == 1000 && floatParameter(*decoded, "focusWidthOct")->get() == 1
        && floatParameter(*decoded, "focusGainDb")->get() == 0
        && saved == juce::MemoryBlock(biasedGolden.data(), biasedGolden.size()), double(saved.getSize()), 44);
    decoded->setStateInformation(focusGolden.data(), int(focusGolden.size()));
    decoded->setParameterPlain("focusGainDb", 0); decoded->getStateInformation(saved);
    check("zero sensitivity still retains edited focus centre and width", saved.getSize() == 56, double(saved.getSize()), 56);
    decoded->setStateInformation(golden.data(), int(golden.size())); decoded->getStateInformation(saved);
    check("SRP1 resets prior focus and bias to exact legacy bytes", decoded->stateWasAccepted() && saved == goldenState, double(saved.getSize()), 40);

    auto *low = floatParameter(*encoded, "lowHz");
    auto *high = floatParameter(*encoded, "highHz");
    if (low && high)
    {
        high->setValueNotifyingHost(high->convertTo0to1(1000));
        // Exercise the actual generic parameter editor path, which bypasses setParameterPlain.
        juce::AudioProcessorParameter *genericLow = low;
        genericLow->setValueNotifyingHost(low->convertTo0to1(4000));
    }
    encoded->getStateInformation(saved); // saved still contains the prior valid golden state on entry
    check("normalized invalid frequency pair refuses fresh save and clears stale bytes",
          low && high && low->get() >= high->get() && !encoded->stateSaveSucceeded() &&
              saved.getSize() == 0,
          double(saved.getSize()), 0);
    if (high)
        high->setValueNotifyingHost(high->convertTo0to1(12000));
    encoded->getStateInformation(saved);
    auto repaired = std::make_unique<SpectralProcessor>();
    repaired->setStateInformation(saved.getData(), (int)saved.getSize());
    const auto *repairedLow = floatParameter(*repaired, "lowHz");
    const auto *repairedHigh = floatParameter(*repaired, "highHz");
    check("corrected normalized pair saves fresh controls and reloads",
          low && high && repairedLow && repairedHigh && encoded->stateSaveSucceeded() &&
              saved.getSize() == 40 && saved != goldenState && repaired->stateWasAccepted() &&
              repairedLow->get() == low->get() && repairedHigh->get() == high->get(),
          double(saved.getSize()), 40);

    // Frequency emphasis qualification: real PCM projections at all six product rates.
    for (double rate : {44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0})
    {
        const auto prefix = juce::String(int(rate)) + " Hz frequency bias: ";
        const int lowBin = int(std::round(500 * SpectralProcessor::fftSize / rate));
        const int highBin = int(std::round(4000 * SpectralProcessor::fftSize / rate));
        Audio tones(2, 65536);
        for (int n = 0; n < tones.getNumSamples(); ++n)
        {
            const float value = float(.125 * (
                std::sin(juce::MathConstants<double>::twoPi * lowBin * n / SpectralProcessor::fftSize) +
                std::sin(juce::MathConstants<double>::twoPi * highBin * n / SpectralProcessor::fftSize)));
            tones.setSample(0, n, value);
            tones.setSample(1, n, -.5f * value);
        }
        auto emphasis = [](SpectralProcessor &p, float bias)
        {
            configure(p);
            p.setParameterPlain("depth", .04f);
            p.setParameterPlain("selectivity", 9);
            p.setParameterPlain("attack", 1);
            if (bias != 0) p.setParameterPlain("frequencyBias", bias);
        };
        std::array<double, 2> lowCuts{}, highCuts{};
        for (size_t sign = 0; sign < 2; ++sign)
        {
            const float bias = sign == 0 ? -6.0f : 6.0f;
            auto processor = std::make_unique<SpectralProcessor>();
            emphasis(*processor, bias);
            const auto output = render(*processor, tones, rate);
            lowCuts[sign] = -20 * std::log10(amplitude(output, lowBin) / amplitude(tones, lowBin));
            highCuts[sign] = -20 * std::log10(amplitude(output, highBin) / amplitude(tones, highBin));
            const double analyticError = std::max(
                std::abs(lowCuts[sign] - expectedBiasedToneCut(lowBin, rate, bias, 6)),
                std::abs(highCuts[sign] - expectedBiasedToneCut(highBin, rate, bias, 6)));
            check(prefix + juce::String(int(bias)) + " dB/oct steady PCM agrees with Hann attenuation oracle",
                  analyticError < .04, analyticError, .04);
            check(prefix + juce::String(int(bias)) + " dB/oct tone cuts stay within maximum",
                  lowCuts[sign] >= -.001 && highCuts[sign] >= -.001 &&
                      lowCuts[sign] <= 6.01 && highCuts[sign] <= 6.01 &&
                      processor->maximumObservedCutDb() <= 6.00001f,
                  std::max(lowCuts[sign], highCuts[sign]), 6.01);
            if (sign == 1)
            {
                double linkedError = 0;
                for (int n = 0; n < output.getNumSamples(); ++n)
                    linkedError = std::max(linkedError, double(std::abs(output.getSample(1, n) + .5f * output.getSample(0, n))));
                check(prefix + "nonzero bias preserves proportional stereo", linkedError < .00002, linkedError, .00002);
                juce::MemoryBlock state;
                processor->getStateInformation(state);
                auto recalled = std::make_unique<SpectralProcessor>();
                recalled->setStateInformation(state.getData(), int(state.getSize()));
                const auto fixed = render(*recalled, tones, rate, true);
                const double chunkError = outputDifference(output, fixed);
                check(prefix + "SRP2 recall and different chunking produce exact PCM",
                      state.getSize() == 44 && recalled->stateWasAccepted() && chunkError == 0 &&
                          recalled->getLatencySamples() == expectedFftSize(rate), chunkError, 0);
                auto delta = std::make_unique<SpectralProcessor>();
                emphasis(*delta, bias);
                delta->setParameterPlain("delta", 1);
                const auto removed = render(*delta, tones, rate);
                auto mixed = std::make_unique<SpectralProcessor>();
                emphasis(*mixed, bias);
                mixed->setParameterPlain("mix", .35f);
                const auto blended = render(*mixed, tones, rate);
                double deltaError = 0, mixError = 0;
                for (int c = 0; c < 2; ++c)
                    for (int n = 0; n < output.getNumSamples(); ++n)
                    {
                        const int latency = expectedFftSize(rate);
                        const float dry = n >= latency ? tones.getSample(c, n - latency) : 0;
                        deltaError = std::max(deltaError, double(std::abs(dry - output.getSample(c, n) - removed.getSample(c, n))));
                        mixError = std::max(mixError, double(std::abs(blended.getSample(c, n) -
                            (dry - .35f * (dry - output.getSample(c, n))))));
                    }
                check(prefix + "nonzero bias delta reconstructs delayed input", deltaError < .00002, deltaError, .00002);
                check(prefix + "nonzero bias mix preserves weighted return", mixError < .00002, mixError, .00002);
            }
        }
        check(prefix + "positive bias favors high tone and negative bias favors low tone",
              highCuts[1] > lowCuts[1] + 2 && lowCuts[0] > highCuts[0] + 2 &&
                  lowCuts[0] > lowCuts[1] && highCuts[1] > highCuts[0],
              std::min(highCuts[1] - lowCuts[1], lowCuts[0] - highCuts[0]), 2);
        auto unbiased = std::make_unique<SpectralProcessor>();
        emphasis(*unbiased, 0);
        juce::MemoryBlock legacy;
        unbiased->getStateInformation(legacy);
        auto legacyRestored = std::make_unique<SpectralProcessor>();
        legacyRestored->setStateInformation(legacy.getData(), int(legacy.getSize()));
        const auto zeroOutput = render(*unbiased, tones, rate);
        const auto legacyOutput = render(*legacyRestored, tones, rate);
        const double zeroError = outputDifference(zeroOutput, legacyOutput);
        check(prefix + "zero bias retains SRP1 and exact restored PCM",
              legacy.getSize() == 40 && legacyRestored->stateWasAccepted() && zeroError == 0, zeroError, 0);
        auto outside = std::make_unique<SpectralProcessor>();
        emphasis(*outside, 6);
        outside->setParameterPlain("lowHz", 800);
        outside->setParameterPlain("highHz", 3000);
        const auto bandOutput = render(*outside, tones, rate);
        const double bandError = alignedError(tones, bandOutput, outside->getLatencySamples());
        check(prefix + "bias leaves both out-of-band tones uncut", bandError < .00001, bandError, .00001);
        if (rate == 48000)
        {
            auto live = std::make_unique<SpectralProcessor>();
            emphasis(*live, 6);
            live->prepareToPlay(rate, 1024);
            Audio segment(2, tones.getNumSamples()), block(2, 1024), previousPeriod(2, 512);
            juce::MidiBuffer midi;
            int stage = 0;
            for (float bias : {6.0f, 0.0f, 6.0f})
            {
                live->setParameterPlain("frequencyBias", bias);
                for (int offset = 0; offset < tones.getNumSamples(); offset += 1024)
                {
                    for (int c = 0; c < 2; ++c)
                        block.copyFrom(c, 0, tones, c, offset, 1024);
                    live->processBlock(block, midi);
                    for (int c = 0; c < 2; ++c)
                        segment.copyFrom(c, offset, block, c, 0, 1024);
                }
                const double lowCut = -20 * std::log10(amplitude(segment, lowBin) / amplitude(tones, lowBin));
                const double highCut = -20 * std::log10(amplitude(segment, highBin) / amplitude(tones, highBin));
                const double error = std::max(std::abs(lowCut - expectedBiasedToneCut(lowBin, rate, bias, 6)),
                                              std::abs(highCut - expectedBiasedToneCut(highBin, rate, bias, 6)));
                check(prefix + "live bias stage " + juce::String(stage) + " settles to intended PCM cuts",
                      error < .04, error, .04);
                if (stage > 0)
                {
                    double queuedError = 0;
                    for (int c = 0; c < 2; ++c)
                        for (int n = 0; n < 512; ++n)
                            queuedError = std::max(queuedError, double(std::abs(segment.getSample(c, n) - previousPeriod.getSample(c, n))));
                    check(prefix + "live bias stage " + juce::String(stage) + " retains queued WOLA history",
                          queuedError < .00001, queuedError, .00001);
                }
                for (int c = 0; c < 2; ++c)
                    previousPeriod.copyFrom(c, 0, segment, c, segment.getNumSamples() - 2048, 512);
                ++stage;
            }
        }
    }
    // Additional sample-rate endpoints qualify neutral reconstruction and latency only.
    for (double rate : {8000.0, 22050.0, 176400.0, 192000.0, 384000.0})
    {
        const auto prefix = juce::String((int)rate) + " Hz endpoint: ";
        const int expectedLatency = expectedFftSize(rate);
        Audio random(2, std::max(10007, 3 * expectedLatency + 7));
        std::mt19937 generator(0x45505231u);
        std::uniform_real_distribution<float> distribution(-.25f, .25f);
        for (int n = 0; n < random.getNumSamples(); ++n)
            for (int c = 0; c < 2; ++c)
                random.setSample(c, n, distribution(generator));
        auto neutral = std::make_unique<SpectralProcessor>();
        neutral->setParameterPlain("depth", 0);
        const auto output = render(*neutral, random, rate);
        const int delay = neutral->getLatencySamples();
        check(prefix + "neutral measured latency matches independent rate-size expectation",
              neutral->isPrepared() && delay == expectedLatency &&
                  neutral->measuredLatencySamples() == expectedLatency,
              delay, expectedLatency);
        check(prefix + "tail length uses the actual prepared analysis window",
            neutral->getTailLengthSeconds() == double(expectedLatency) / rate,
            neutral->getTailLengthSeconds(), double(expectedLatency) / rate);
        Audio impulse(2, 3 * expectedLatency + 7); impulse.clear(); impulse.setSample(0, 0, 1); impulse.setSample(1, 0, -1);
        const auto impulseOutput = render(*neutral, impulse, rate);
        int impulsePosition = 0; float impulsePeak = 0;
        for (int n = 0; n < impulseOutput.getNumSamples(); ++n)
            if (std::abs(impulseOutput.getSample(0, n)) > impulsePeak)
            { impulsePeak = std::abs(impulseOutput.getSample(0, n)); impulsePosition = n; }
        const double impulseError = alignedError(impulse, impulseOutput, expectedLatency);
        check(prefix + "independent impulse verifies PDC and opposite-polarity reconstruction",
            neutral->isPrepared() && impulsePosition == expectedLatency && impulseError <= 1e-5,
            impulseError, 1e-5);
        const double error = alignedError(random, output, delay);
        check(prefix + "neutral unequal-block aligned max residual", error <= 1e-5, error, 1e-5);
        double squaredResidual = 0;
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < random.getNumSamples(); ++n)
            {
                const double expected = n >= delay ? random.getSample(c, n - delay) : 0;
                const double residual = output.getSample(c, n) - expected;
                squaredResidual += residual * residual;
            }
        const double rmsResidual = std::sqrt(squaredResidual / (2 * random.getNumSamples()));
        check(prefix + "neutral aligned RMS residual", rmsResidual <= 1e-6, rmsResidual, 1e-6);
        auto dry = std::make_unique<SpectralProcessor>();
        configure(*dry);
        dry->setParameterPlain("mix", 0);
        const auto dryOutput = render(*dry, random, rate);
        const double dryError = alignedError(random, dryOutput, dry->getLatencySamples());
        check(prefix + "mix zero delayed identity",
              dry->isPrepared() && dry->getLatencySamples() == expectedLatency && dryError == 0,
              dryError, 0);
    }
    const double centreDb = SpectralProcessor::focusSensitivityDb(1000, 1000, 1, 6);
    const double halfUp = SpectralProcessor::focusSensitivityDb(1000 * std::sqrt(2.), 1000, 1, 6);
    const double halfDown = SpectralProcessor::focusSensitivityDb(1000 / std::sqrt(2.), 1000, 1, 6);
    check("focus sensitivity has declared centre and octave FWHM", centreDb == 6
        && std::abs(halfUp - 3) < 1e-12 && std::abs(halfDown - 3) < 1e-12, std::abs(halfUp - 3), 1e-12);
    check("focus sensitivity invalid domain is rejected", std::isnan(SpectralProcessor::focusSensitivityDb(0, 1000, 1, 6))
        && std::isnan(SpectralProcessor::focusSensitivityDb(1000, 1000, 0, 6)), 0, 0);
    for (double rate : {44100., 48000., 88200., 96000., 176400., 192000.})
    {
        constexpr int lowBin = 10, highBin = 100;
        Audio tones(2, 32 * SpectralProcessor::fftSize);
        for (int n = 0; n < tones.getNumSamples(); ++n)
        {
            const float tone = float(.15 * (std::sin(juce::MathConstants<double>::twoPi * lowBin * n / SpectralProcessor::fftSize)
                + std::sin(juce::MathConstants<double>::twoPi * highBin * n / SpectralProcessor::fftSize)));
            tones.setSample(0, n, tone); tones.setSample(1, n, -.5f * tone);
        }
        std::array<double, 3> highCuts{}, lowCuts{};
        int index = 0;
        for (float sensitivity : {-6.f, 0.f, 6.f})
        {
            auto focused = std::make_unique<SpectralProcessor>();
            configure(*focused); focused->setParameterPlain("depth", .04f); focused->setParameterPlain("maxCut", 12);
            focused->setParameterPlain("selectivity", 9); focused->setParameterPlain("attack", 1);
            focused->setParameterPlain("focusHz", float(highBin * rate / SpectralProcessor::fftSize));
            focused->setParameterPlain("focusWidthOct", 1); focused->setParameterPlain("focusGainDb", sensitivity);
            const auto output = render(*focused, tones, rate);
            highCuts[size_t(index)] = -20 * std::log10(amplitude(output, highBin) / .15);
            lowCuts[size_t(index)] = -20 * std::log10(amplitude(output, lowBin) / .15);
            const auto centre = floatParameter(*focused, "focusHz")->get();
            const double error = std::max(std::abs(highCuts[size_t(index)] - expectedFocusedToneCut(highBin, rate, centre, 1, sensitivity)),
                std::abs(lowCuts[size_t(index)] - expectedFocusedToneCut(lowBin, rate, centre, 1, sensitivity)));
            const auto prefix = juce::String(rate, 0) + "Hz focus " + juce::String(sensitivity, 0) + "dB: ";
            check(prefix + "actual PCM matches independent Hann sensitivity oracle", error < .04, error, .04);
            double stereoError = 0;
            for (int n = 0; n < output.getNumSamples(); ++n)
                stereoError = std::max(stereoError, std::abs(double(output.getSample(1, n)) + .5 * output.getSample(0, n)));
            check(prefix + "linked stereo and rate-scaled latency remain", stereoError < 2e-5 && focused->getLatencySamples() == expectedFftSize(rate)
                && focused->maximumObservedCutDb() <= 12.00001f, stereoError, 2e-5);
            juce::MemoryBlock state; focused->getStateInformation(state);
            auto recalled = std::make_unique<SpectralProcessor>(); recalled->setStateInformation(state.getData(), int(state.getSize()));
            const auto reloadedOutput = render(*recalled, tones, rate, true);
            const double chunkError = outputDifference(output, reloadedOutput);
            check(prefix + "SRP3 recall and alternate callback sizes retain exact PCM", recalled->stateWasAccepted()
                && state.getSize() == 56 && chunkError == 0, chunkError, 0);
            ++index;
        }
        const auto prefix = juce::String(rate, 0) + "Hz focus: ";
        check(prefix + "positive and negative sensitivity steer only the intended region", highCuts[0] + 1 < highCuts[1]
            && highCuts[1] + 1 < highCuts[2] && std::abs(lowCuts[0] - lowCuts[2]) < .01,
            highCuts[2] - highCuts[0], 2);
        if (rate == 48000)
        {
            auto live = std::make_unique<SpectralProcessor>(); configure(*live);
            live->setParameterPlain("depth", .04f); live->setParameterPlain("maxCut", 12);
            live->setParameterPlain("selectivity", 9); live->setParameterPlain("attack", 1);
            live->prepareToPlay(rate, 1024);
            Audio segment(2, tones.getNumSamples()), block(2, 1024); juce::MidiBuffer midi;
            for (auto [gain, bin, width, highHz] : {std::tuple{6.f, highBin, 1.f, 20000.f}, std::tuple{0.f, highBin, 1.f, 20000.f},
                std::tuple{-6.f, highBin, 1.f, 20000.f}, std::tuple{6.f, lowBin, 1.f, 20000.f}, std::tuple{6.f, highBin, .5f, 20000.f},
                std::tuple{6.f, highBin, .75f, 1000.f}, std::tuple{6.f, highBin, .75f, 20000.f}})
            {
                live->setParameterPlain("focusGainDb", gain);
                live->setParameterPlain("focusHz", float(bin * rate / SpectralProcessor::fftSize));
                live->setParameterPlain("focusWidthOct", width);
                const bool rangeApplied = live->setParameterPlain("highHz", highHz);
                for (int offset = 0; offset < tones.getNumSamples(); offset += 1024)
                {
                    for (int c = 0; c < 2; ++c) block.copyFrom(c, 0, tones, c, offset, 1024);
                    live->processBlock(block, midi);
                    for (int c = 0; c < 2; ++c) segment.copyFrom(c, offset, block, c, 0, 1024);
                }
                const auto centre = floatParameter(*live, "focusHz")->get();
                const double cut = -20 * std::log10(amplitude(segment, highBin) / .15);
                const double expected = highBin * rate / SpectralProcessor::fftSize > highHz
                    ? 0.0 : expectedFocusedToneCut(highBin, rate, centre, width, gain);
                const double error = std::abs(cut - expected);
                check("live focus cache refresh / " + juce::String(gain) + "dB / bin" + juce::String(bin)
                    + " / width" + juce::String(width) + " / upper Hz " + juce::String(highHz),
                    rangeApplied && error < .04 && live->getLatencySamples() == 2048, error, .04);
            }
        }
    }
    // Fixed physical Hz, not bin numbers taken from the implementation. Every
    // 48k-family rate has the same 23.4375 Hz grid; defaults should apply the
    // same 3 dB ceiling to the separated four-harmonic input. The 44.1k family
    // retains its original, slightly finer grid rather than changing 44.1k PCM.
    for (double rate : {44100., 48000., 88200., 96000., 176400., 192000., 384000.})
    {
        const int nfft = expectedFftSize(rate), count = 16 * nfft;
        Audio harmonics(2, 32 * nfft);
        for (int n = 0; n < harmonics.getNumSamples(); ++n)
        {
            double value = 0;
            for (int harmonic = 1; harmonic <= 4; ++harmonic)
                value += .1 * std::sin(juce::MathConstants<double>::twoPi * 937.5 * harmonic * n / rate);
            harmonics.setSample(0, n, float(value)); harmonics.setSample(1, n, -.5f * float(value));
        }
        auto processor = std::make_unique<SpectralProcessor>();
        juce::MemoryBlock before, after; processor->getStateInformation(before);
        const auto output = render(*processor, harmonics, rate, false, &rateTimingObservations); processor->getStateInformation(after);
        for (int harmonic = 1; harmonic <= 4; ++harmonic)
        {
            const double hz = 937.5 * harmonic;
            const double cut = -20 * std::log10(amplitudeHz(output, hz, rate, count) / amplitudeHz(harmonics, hz, rate, count));
            // The 44.1k family is not bin-centred. Its off-grid Hann tails need
            // not produce exactly the 48k-family ceiling; compare those rates
            // within their own family below instead of widening a PCM oracle.
            if (rate == 48000 || rate == 96000 || rate == 192000 || rate == 384000)
                check(juce::String(rate, 0) + "Hz fixed937.5Hz harmonic" + juce::String(harmonic) + " reaches default3dB PCM cut",
                    std::abs(cut - 3) < .04, cut, .04);
            else
            {
                auto* observation = new juce::DynamicObject();
                observation->setProperty("rate", rate); observation->setProperty("frequencyHz", hz);
                observation->setProperty("cutDb", cut); observation->setProperty("family", "44.1k");
                harmonicObservations.add(juce::var(observation));
                if (rate == 44100) familyCuts[size_t(harmonic - 1)] = cut;
                else
                    check(juce::String(rate, 0) + "Hz fixed937.5Hz harmonic" + juce::String(harmonic) + " preserves44.1k-family PCM cut",
                        std::abs(cut - familyCuts[size_t(harmonic - 1)]) < .04, cut - familyCuts[size_t(harmonic - 1)], .04);
            }
        }
        check(juce::String(rate, 0) + "Hz analysis size is runtime-only and defaults retain original state bytes",
            processor->isPrepared() && processor->getLatencySamples() == nfft && before == after && before.getSize() == 40,
            processor->getLatencySamples(), nfft);
        if (rate >= 96000)
        {
            auto recalled = std::make_unique<SpectralProcessor>(); recalled->setStateInformation(before.getData(), int(before.getSize()));
            const auto fixed = render(*recalled, harmonics, rate, true);
            const double error = outputDifference(output, fixed);
            check(juce::String(rate, 0) + "Hz high-rate legacy-state recall and unequal callback sizes retain exact PCM",
                recalled->stateWasAccepted() && error == 0, error, 0);
        }
    }
    for (double rate : {48000., 96000., 192000.})
    {
        const int nfft = expectedFftSize(rate), count = 16 * nfft;
        Audio tones(2, 32 * nfft);
        for (int n = 0; n < tones.getNumSamples(); ++n)
        {
            double value = .2 * std::sin(juce::MathConstants<double>::twoPi * 1500 * n / rate)
                + .006 * std::sin(juce::MathConstants<double>::twoPi * 1734.375 * n / rate);
            for (int k = 48; k <= 80; ++k)
                if (std::abs(k - 64) > 2 && std::abs(k - 74) > 2)
                    value += .0015 * std::sin(juce::MathConstants<double>::twoPi * (k * 23.4375) * n / rate + k * .618);
            tones.setSample(0, n, float(value)); tones.setSample(1, n, -float(value));
        }
        auto dense = std::make_unique<SpectralProcessor>(); configure(*dense);
        const auto denseOutput = render(*dense, tones, rate);
        const double resonanceDb = 20 * std::log10(amplitudeHz(denseOutput, 1500, rate, count) / amplitudeHz(tones, 1500, rate, count));
        const double neighborDb = 20 * std::log10(amplitudeHz(denseOutput, 1734.375, rate, count) / amplitudeHz(tones, 1734.375, rate, count));
        check(juce::String(rate, 0) + "Hz fixed1500/1734.375Hz dense input suppresses peak within original ceiling",
            resonanceDb < -2 && resonanceDb >= -6.1 && dense->maximumObservedCutDb() <= 6.00001f, resonanceDb, -2);
        check(juce::String(rate, 0) + "Hz fixed234.375Hz neighboring separation preserves quiet tone within1dB",
            std::abs(neighborDb) < 1, neighborDb, 1);
        Audio lowTone(2, 32 * nfft);
        for (int n = 0; n < lowTone.getNumSamples(); ++n)
        {
            const float value = float(.1 * std::sin(juce::MathConstants<double>::twoPi * 93.75 * n / rate));
            lowTone.setSample(0, n, value); lowTone.setSample(1, n, -value);
        }
        auto lowProcessor = std::make_unique<SpectralProcessor>(); lowProcessor->setParameterPlain("lowHz", 20);
        const auto lowOutput = render(*lowProcessor, lowTone, rate);
        const double lowCut = -20 * std::log10(amplitudeHz(lowOutput, 93.75, rate, count) / amplitudeHz(lowTone, 93.75, rate, count));
        check(juce::String(rate, 0) + "Hz fixed93.75Hz tone remains eligible above the original bin gate",
            std::abs(lowCut - 3) < .04, lowCut, .04);
    }
    // Reuse a large prepared workspace at the original size: stale inactive
    // storage must never participate in the inverse scale or WOLA history.
    Audio recycledInput(2, 24001);
    for (int n = 0; n < recycledInput.getNumSamples(); ++n)
    {
        const float value = float(.1 * std::sin(n * .117));
        recycledInput.setSample(0, n, value); recycledInput.setSample(1, n, -value);
    }
    auto recycled = std::make_unique<SpectralProcessor>(); recycled->setParameterPlain("depth", 0);
    const auto highRateOutput = render(*recycled, recycledInput, 384000);
    const double highRateNull = alignedError(recycledInput, highRateOutput, 16384);
    const auto recycledOutput = render(*recycled, recycledInput, 48000);
    auto freshNeutral = std::make_unique<SpectralProcessor>(); freshNeutral->setParameterPlain("depth", 0);
    const auto freshOutput = render(*freshNeutral, recycledInput, 48000, true);
    const double recycledError = outputDifference(recycledOutput, freshOutput);
    check("large-to-original analysis preparation clears history and ignores inactive storage",
        highRateNull <= 1e-5 && recycled->isPrepared() && recycled->getLatencySamples() == 2048 && recycledError == 0,
        recycledError, 0);
    recycled->prepareToPlay(384001, 1024);
    check("invalid rate after valid preparation clears readiness latency and display rate",
        !recycled->isPrepared() && recycled->getLatencySamples() == 0 && recycled->reductionDisplay().sampleRate == 0, 0, 0);
    // Short is a separate fixed machine. Keep all legacy expectations above
    // unchanged; neither short latency nor short spectral cuts qualify a live
    // system-output route or perceptual listening quality.
    using Mode = SpectralProcessor::AnalysisMode;
    for (auto [rate, size] : {std::pair{8000., 1024}, std::pair{44100., 1024}, std::pair{48000., 1024},
        std::pair{88200., 2048}, std::pair{96000., 2048}, std::pair{176400., 4096},
        std::pair{192000., 4096}, std::pair{384000., 8192}})
        check(juce::String(rate, 0) + "Hz short FFT matches independent numeric expectation",
            SpectralProcessor::fftSizeForSampleRate(rate, Mode::shortWindow) == size,
            SpectralProcessor::fftSizeForSampleRate(rate, Mode::shortWindow), size);
    check("short FFT rejects nonfinite and out-of-domain rates",
        SpectralProcessor::fftSizeForSampleRate(7999, Mode::shortWindow) == 0
        && SpectralProcessor::fftSizeForSampleRate(384001, Mode::shortWindow) == 0
        && SpectralProcessor::fftSizeForSampleRate(std::numeric_limits<double>::infinity(), Mode::shortWindow) == 0
        && SpectralProcessor::fftSizeForSampleRate(std::numeric_limits<double>::quiet_NaN(), Mode::shortWindow) == 0,
        0, 0);
    {
        auto standard = std::make_unique<SpectralProcessor>();
        auto shortProcessor = std::make_unique<SpectralProcessor>(Mode::shortWindow);
        const auto& oldParameters = standard->getParameters();
        const auto& shortParameters = shortProcessor->getParameters();
        bool sameDefaults = oldParameters.size() == shortParameters.size();
        for (int n = 0; sameDefaults && n < oldParameters.size(); ++n)
        {
            const auto* oldValue = dynamic_cast<juce::RangedAudioParameter*>(oldParameters[n]);
            const auto* shortValue = dynamic_cast<juce::RangedAudioParameter*>(shortParameters[n]);
            sameDefaults = oldValue && shortValue && oldValue->getParameterID() == shortValue->getParameterID()
                && oldValue->getValue() == shortValue->getValue()
                && oldValue->getDefaultValue() == shortValue->getDefaultValue();
        }
        juce::MemoryBlock oldState, shortState;
        standard->getStateInformation(oldState); shortProcessor->getStateInformation(shortState);
        check("short fixed mode keeps parameter identities/order/defaults but has a distinct name and state",
            sameDefaults && standard->mode() == Mode::standard && shortProcessor->mode() == Mode::shortWindow
            && standard->getName() == "Spectral Resonance" && shortProcessor->getName() == "Spectral Resonance Short"
            && oldState.getSize() == 40 && shortState.getSize() == 56 && oldState != shortState,
            double(shortState.getSize()), 56);
    }
    juce::Array<juce::var> shortWindowObservations;
    for (auto [rate, nfft] : {std::pair{44100., 1024}, std::pair{48000., 1024}, std::pair{96000., 2048},
        std::pair{192000., 4096}, std::pair{384000., 8192}})
    {
        const auto prefix = juce::String(rate, 0) + "Hz short: ";
        auto neutral = std::make_unique<SpectralProcessor>(Mode::shortWindow);
        neutral->setParameterPlain("depth", 0);
        Audio impulse(2, 3 * nfft + 17); impulse.clear();
        impulse.setSample(0, 0, 1); impulse.setSample(1, 0, -1);
        const auto impulseOutput = render(*neutral, impulse, rate);
        int measured = 0; float peak = 0;
        for (int n = 0; n < impulseOutput.getNumSamples(); ++n)
            if (std::abs(impulseOutput.getSample(0, n)) > peak)
            { peak = std::abs(impulseOutput.getSample(0, n)); measured = n; }
        const double impulseError = alignedError(impulse, impulseOutput, nfft);
        check(prefix + "independent neutral impulse verifies measured and declared PDC",
            neutral->isPrepared() && measured == nfft && neutral->getLatencySamples() == nfft
            && neutral->measuredLatencySamples() == nfft && impulseError <= 1e-5,
            impulseError, 1e-5);
        check(prefix + "tail uses the actual prepared short analysis window",
            neutral->getTailLengthSeconds() == double(nfft) / rate,
            neutral->getTailLengthSeconds(), double(nfft) / rate);
        Audio phases(2, 4 * nfft + 17); phases.clear();
        const int hop = nfft / 4;
        for (int position : {1, hop - 1, hop, hop + 1, nfft - 1, nfft + 1, 2 * nfft + 7})
        {
            phases.setSample(0, position, .25f); phases.setSample(1, position, -.125f);
        }
        const auto phaseOutput = render(*neutral, phases, rate);
        const double phaseError = alignedError(phases, phaseOutput, nfft);
        check(prefix + "neutral transients at multiple hop phases reconstruct and flush tail",
            phaseError <= 1e-5, phaseError, 1e-5);
        Audio random(2, std::max(12007, 5 * nfft + 19)); random.clear();
        std::mt19937 generator(0x53525034u);
        std::uniform_real_distribution<float> distribution(-.25f, .25f);
        for (int n = 0; n < random.getNumSamples() - nfft; ++n)
            for (int c = 0; c < 2; ++c) random.setSample(c, n, distribution(generator));
        const auto randomOutput = render(*neutral, random, rate);
        const double randomError = alignedError(random, randomOutput, nfft);
        check(prefix + "neutral independent stereo unequal-block aligned null",
            randomError <= 1e-5, randomError, 1e-5);
        const auto fixedRandom = render(*neutral, random, rate, true);
        const double neutralChunkError = outputDifference(randomOutput, fixedRandom);
        check(prefix + "neutral fixed and varied callback sizes produce identical PCM",
            neutralChunkError == 0, neutralChunkError, 0);
        auto dry = std::make_unique<SpectralProcessor>(Mode::shortWindow); configure(*dry);
        dry->setParameterPlain("mix", 0);
        const auto dryOutput = render(*dry, random, rate);
        const double dryError = alignedError(random, dryOutput, nfft);
        check(prefix + "mix zero is exact delayed identity",
            dry->isPrepared() && dry->getLatencySamples() == nfft && dryError == 0, dryError, 0);
        // Fixed physical frequencies also run off-grid at 44.1k. This checks a
        // bounded peak/quiet-neighbor example, not equivalent legacy selectivity.
        Audio tones(2, 32 * nfft);
        for (int n = 0; n < tones.getNumSamples(); ++n)
        {
            const float value = float(.2 * std::sin(juce::MathConstants<double>::twoPi * 1500 * n / rate)
                + .006 * std::sin(juce::MathConstants<double>::twoPi * 1734.375 * n / rate));
            tones.setSample(0, n, value); tones.setSample(1, n, -value);
        }
        auto active = std::make_unique<SpectralProcessor>(Mode::shortWindow); configure(*active);
        const auto wet = render(*active, tones, rate);
        const int count = 16 * nfft;
        const double resonanceDb = 20 * std::log10(amplitudeHz(wet, 1500, rate, count) / amplitudeHz(tones, 1500, rate, count));
        const double neighborDb = 20 * std::log10(amplitudeHz(wet, 1734.375, rate, count) / amplitudeHz(tones, 1734.375, rate, count));
        double polarityError = 0; bool finite = true;
        for (int n = 0; n < wet.getNumSamples(); ++n)
        {
            polarityError = std::max(polarityError, double(std::abs(wet.getSample(0, n) + wet.getSample(1, n))));
            for (int c = 0; c < 2; ++c) finite = finite && std::isfinite(wet.getSample(c, n));
        }
        check(prefix + "fixed1500Hz peak attenuates within configured ceiling",
            active->isPrepared() && resonanceDb < -2 && resonanceDb >= -6.1
            && active->maximumObservedCutDb() <= 6.00001f, resonanceDb, -2);
        check(prefix + "fixed1734.375Hz quiet neighbor stays within1dB in this probe",
            std::abs(neighborDb) < 1, neighborDb, 1);
        check(prefix + "active PCM stays finite and opposite-polarity stereo remains linked",
            finite && polarityError < 2e-5, polarityError, 2e-5);
        const auto fixedWet = render(*active, tones, rate, true);
        const double activeChunkError = outputDifference(wet, fixedWet);
        check(prefix + "active fixed and varied callback sizes produce identical PCM",
            activeChunkError == 0, activeChunkError, 0);
        auto delta = std::make_unique<SpectralProcessor>(Mode::shortWindow); configure(*delta);
        delta->setParameterPlain("delta", 1);
        const auto removed = render(*delta, tones, rate);
        double deltaError = 0;
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < wet.getNumSamples(); ++n)
            {
                const float original = n >= nfft ? tones.getSample(c, n - nfft) : 0;
                deltaError = std::max(deltaError, double(std::abs(original - wet.getSample(c, n) - removed.getSample(c, n))));
            }
        check(prefix + "Delta plus wet reconstructs delayed input", deltaError < 2e-5, deltaError, 2e-5);
        juce::MemoryBlock state; active->getStateInformation(state);
        auto recalled = std::make_unique<SpectralProcessor>(Mode::shortWindow);
        recalled->setStateInformation(state.getData(), int(state.getSize()));
        const auto recalledWet = render(*recalled, tones, rate);
        const double recallError = outputDifference(wet, recalledWet);
        check(prefix + "fresh short state recall preserves fixed mode latency and exact PCM",
            active->stateSaveSucceeded() && state.getSize() == 56 && recalled->stateWasAccepted()
            && recalled->mode() == Mode::shortWindow && recalled->getLatencySamples() == nfft && recallError == 0,
            recallError, 0);
        auto* observation = new juce::DynamicObject();
        observation->setProperty("rate", rate); observation->setProperty("fftSize", nfft);
        observation->setProperty("latencyMilliseconds", 1000.0 * nfft / rate);
        observation->setProperty("binSpacingHz", rate / nfft);
        observation->setProperty("firstEligibleBinHz", 3 * rate / nfft);
        observation->setProperty("neighborhoodRadiusHz", 16 * rate / nfft);
        observation->setProperty("peakCutDb", -resonanceDb); observation->setProperty("quietNeighborCutDb", -neighborDb);
        if (rate != 44100)
        {
            // At these rates 93.75Hz is short bin2. Only its upper Hann sidebin3
            // is eligible; the center is below the unchanged k>2 gate. WOLA
            // weights predict a partial cut, not a completely untouched tone.
            Audio lowTone(2, 32 * nfft);
            for (int n = 0; n < lowTone.getNumSamples(); ++n)
            {
                const float value = float(.1 * std::sin(juce::MathConstants<double>::twoPi * 93.75 * n / rate));
                lowTone.setSample(0, n, value); lowTone.setSample(1, n, -value);
            }
            auto lowProcessor = std::make_unique<SpectralProcessor>(Mode::shortWindow);
            lowProcessor->setParameterPlain("lowHz", 20);
            const auto lowOutput = render(*lowProcessor, lowTone, rate);
            const double lowCut = -20 * std::log10(amplitudeHz(lowOutput, 93.75, rate, count) / amplitudeHz(lowTone, 93.75, rate, count));
            const double expectedCut = -20 * std::log10(5.0 / 6 + std::pow(10.0, -3.0 / 20) / 6);
            check(prefix + "fixed93.75Hz lower-bin tradeoff matches independent Hann-sideband oracle",
                std::abs(lowCut - expectedCut) < .04, lowCut - expectedCut, .04);
            observation->setProperty("lowerBin93_75HzCutDb", lowCut);
        }
        shortWindowObservations.add(juce::var(observation));
    }
    {
        // Independent SRP4 bytes bind the complete parameter vector to Short.
        constexpr std::array<uint8_t, 56> shortGolden{
            0x34, 0x50, 0x52, 0x53,
            0x00, 0x00, 0x00, 0x3f, 0x00, 0x00, 0xc0, 0x40,
            0x00, 0x00, 0x10, 0x41, 0x00, 0x00, 0x80, 0x41,
            0x00, 0x00, 0x00, 0x43, 0x00, 0x00, 0x80, 0x43,
            0x00, 0x00, 0x80, 0x46, 0x00, 0x00, 0x80, 0x3e,
            0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x80, 0x3f,
            0x00, 0x00, 0xfa, 0x44, 0x00, 0x00, 0x00, 0x3f,
            0x00, 0x00, 0xc0, 0xc0};
        const juce::MemoryBlock goldenShort(shortGolden.data(), shortGolden.size());
        auto writer = std::make_unique<SpectralProcessor>(Mode::shortWindow);
        bool shortConfigured = true;
        for (size_t n = 0; n < goldenIds.size(); ++n)
            shortConfigured = writer->setParameterPlain(goldenIds[n], goldenValues[n]) && shortConfigured;
        shortConfigured = writer->setParameterPlain("delta", 1) && shortConfigured;
        shortConfigured = writer->setParameterPlain("frequencyBias", 1) && shortConfigured;
        shortConfigured = writer->setParameterPlain("focusHz", 2000) && shortConfigured;
        shortConfigured = writer->setParameterPlain("focusWidthOct", .5f) && shortConfigured;
        shortConfigured = writer->setParameterPlain("focusGainDb", -6) && shortConfigured;
        juce::MemoryBlock encodedShort; writer->getStateInformation(encodedShort);
        check("SRP4 encoder matches independent full13value golden bytes",
            shortConfigured && writer->stateSaveSucceeded() && encodedShort == goldenShort, double(encodedShort.getSize()), 56);
        auto reader = std::make_unique<SpectralProcessor>(Mode::shortWindow);
        reader->setStateInformation(shortGolden.data(), int(shortGolden.size()));
        juce::MemoryBlock decodedShort; reader->getStateInformation(decodedShort);
        check("SRP4 decoder reads all independent golden controls without changing fixed mode",
            reader->stateWasAccepted() && reader->mode() == Mode::shortWindow && decodedShort == goldenShort,
            double(decodedShort.getSize()), 56);
        auto reject = [&](SpectralProcessor& receiver, const juce::String& name, const juce::MemoryBlock& data)
        {
            const auto modeBefore = receiver.mode();
            juce::MemoryBlock before, after; receiver.getStateInformation(before);
            receiver.setStateInformation(data.getData(), int(data.getSize()));
            receiver.getStateInformation(after);
            check(name, !receiver.stateWasAccepted() && receiver.stateSaveSucceeded()
                && receiver.mode() == modeBefore && before == after, receiver.stateWasAccepted() ? 1 : 0, 0);
        };
        auto standard = std::make_unique<SpectralProcessor>();
        reject(*standard, "standard rejects SRP4 atomically and retains original legacy bytes", goldenShort);
        reject(*reader, "short rejects SRP1 atomically and retains all original controls", goldenState);
        standard->setParameterPlain("frequencyBias", 1);
        juce::MemoryBlock srp2; standard->getStateInformation(srp2);
        reject(*reader, "short rejects SRP2 atomically and retains all original controls", srp2);
        standard->setParameterPlain("focusHz", 2000);
        juce::MemoryBlock srp3; standard->getStateInformation(srp3);
        reject(*reader, "short rejects SRP3 atomically and retains all original controls", srp3);
        const auto putLe = [](juce::MemoryBlock& bytes, size_t offset, uint32_t bits)
        {
            auto* destination = static_cast<uint8_t*>(bytes.getData());
            for (size_t n = 0; n < 4; ++n) destination[offset + n] = static_cast<uint8_t>(bits >> (8 * n));
        };
        auto invalid = goldenShort; invalid.setSize(55);
        reject(*reader, "short rejects truncated SRP4 atomically", invalid);
        invalid = goldenShort; putLe(invalid, 4, 0x7fc00000u);
        reject(*reader, "short rejects nonfinite SRP4 atomically", invalid);
        invalid = goldenShort; putLe(invalid, 24, 0x457a0000u); putLe(invalid, 28, 0x44fa0000u);
        reject(*reader, "short rejects reversed-band SRP4 atomically", invalid);
        invalid = goldenShort; putLe(invalid, 36, 0x3f000000u);
        reject(*reader, "short rejects fractionalDelta SRP4 atomically", invalid);
        auto recycledShort = std::make_unique<SpectralProcessor>(Mode::shortWindow);
        recycledShort->setParameterPlain("depth", 0);
        const auto larger = render(*recycledShort, recycledInput, 384000);
        const double largerError = alignedError(recycledInput, larger, 8192);
        const auto smaller = render(*recycledShort, recycledInput, 48000);
        auto fresh = std::make_unique<SpectralProcessor>(Mode::shortWindow); fresh->setParameterPlain("depth", 0);
        const auto freshShort = render(*fresh, recycledInput, 48000, true);
        const double recycleError = outputDifference(smaller, freshShort);
        check("short large-to-small preparation clears history and retains exact neutral PCM",
            largerError <= 1e-5 && recycledShort->isPrepared() && recycledShort->getLatencySamples() == 1024
            && recycleError == 0, recycleError, 0);
        recycledShort->prepareToPlay(384001, 1024);
        check("short invalid reprepare clears readiness latency and display rate",
            !recycledShort->isPrepared() && recycledShort->getLatencySamples() == 0
            && recycledShort->reductionDisplay().sampleRate == 0, 0, 0);
    }
    // Protection shares the existing FFT, overlap, stereo linking and release.
    // These are bounded bin-centred observations, not a hard-notch or listening claim.
    juce::Array<juce::var> protectionObservations;
    const auto protectedEnabled = [](SpectralProcessor& processor)
    {
        auto* parameter = dynamic_cast<juce::AudioParameterBool*>(processor.getParameters()[13]);
        return parameter && parameter->get();
    };
    {
        SpectralProcessor defaults;
        const auto& parameters = defaults.getParameters();
        const auto* enabled = dynamic_cast<juce::AudioParameterBool*>(parameters[13]);
        check("protection appends exact host indices and disabled defaults after the old13 parameters",
            parameters.size() == 17 && enabled && enabled->paramID == "protectEnabled" && !enabled->get()
            && parameters[14] == floatParameter(defaults,"protectLowHz")
            && parameters[15] == floatParameter(defaults,"protectHighHz")
            && floatParameter(defaults,"protectLowHz")->get() == 2000
            && floatParameter(defaults,"protectHighHz")->get() == 6000, parameters.size(), 17);
        check("protection plain setters reject nonfinite bounds reversed intervals and fractional enable",
            !defaults.setParameterPlain("protectEnabled",.5f)
            && !defaults.setParameterPlain("protectLowHz",6000)
            && !defaults.setParameterPlain("protectHighHz",2000)
            && !defaults.setParameterPlain("protectLowHz",19)
            && !defaults.setParameterPlain("protectHighHz",20001)
            && !defaults.setParameterPlain("protectLowHz",std::numeric_limits<float>::quiet_NaN()),0,0);
    }
    for (const auto [mode,nfft,magic] : {std::tuple{Mode::standard,2048,uint8_t{0x36}},
        std::tuple{Mode::shortWindow,1024,uint8_t{0x37}},std::tuple{Mode::bassLong,8192,uint8_t{0x38}}})
    {
        const auto prefix = juce::String("Protection ") + juce::String(int(magic)-0x30) + ": ";
        Audio input(2,32*nfft);
        for (int n=0;n<input.getNumSamples();++n)
        {
            const auto value=float(.1*std::sin(juce::MathConstants<double>::twoPi*3000*n/48000.)
                +.1*std::sin(juce::MathConstants<double>::twoPi*9000*n/48000.));
            input.setSample(0,n,value); input.setSample(1,n,-value);
        }
        auto disabled=std::make_unique<SpectralProcessor>(mode); configure(*disabled);
        const auto oldPath=render(*disabled,input,48000);
        disabled->setParameterPlain("protectLowHz",100);
        disabled->setParameterPlain("protectHighHz",19000);
        const auto disabledCustom=render(*disabled,input,48000);
        const auto disabledDifference=outputDifference(oldPath,disabledCustom);
        check(prefix+"disabled protection leaves every sample identical despite custom bounds",
            disabledDifference==0,disabledDifference,0);
        auto protectedProcessor=std::make_unique<SpectralProcessor>(mode); configure(*protectedProcessor);
        protectedProcessor->setParameterPlain("protectEnabled",1);
        const auto wet=render(*protectedProcessor,input,48000);
        const int count=16*nfft;
        const double protectedDb=20*std::log10(amplitudeHz(wet,3000,48000,count)/amplitudeHz(input,3000,48000,count));
        const double outsideDb=20*std::log10(amplitudeHz(wet,9000,48000,count)/amplitudeHz(input,9000,48000,count));
        const double priorDb=20*std::log10(amplitudeHz(oldPath,3000,48000,count)/amplitudeHz(input,3000,48000,count));
        check(prefix+"actual3000Hz protected tone stays within0.04dB while previously cut",
            std::abs(protectedDb)<.04 && priorDb < -5.9,protectedDb,.04);
        check(prefix+"actual9000Hz outside tone retains the existing6dB suppression",
            outsideDb < -5.9 && outsideDb >= -6.1,outsideDb,-5.9);
        check(prefix+"protection does not change independently expected FFT latency or PDC",
            protectedProcessor->isPrepared() && protectedProcessor->getLatencySamples()==nfft
            && protectedProcessor->measuredLatencySamples()==nfft && disabled->getLatencySamples()==nfft,
            protectedProcessor->getLatencySamples(),nfft);
        if (mode==Mode::standard)
        {
            SpectralProcessor delta; configure(delta); delta.setParameterPlain("protectEnabled",1); delta.setParameterPlain("delta",1);
            const auto removed=render(delta,input,48000);
            double reconstruction=0;
            for (int c=0;c<2;++c) for (int n=0;n<input.getNumSamples();++n)
            {
                const float dry=n>=nfft?input.getSample(c,n-nfft):0;
                reconstruction=std::max(reconstruction,double(std::abs(dry-wet.getSample(c,n)-removed.getSample(c,n))));
            }
            SpectralProcessor dry; configure(dry); dry.setParameterPlain("protectEnabled",1); dry.setParameterPlain("mix",0);
            const auto raw=render(dry,input,48000);
            check("enabled protection retains Delta reconstruction and exact Mix0 delayed identity",
                reconstruction<2e-5 && alignedError(input,raw,nfft)==0,reconstruction,2e-5);
        }
        auto* observation=new juce::DynamicObject;
        observation->setProperty("mode",int(mode)); observation->setProperty("fftSize",nfft);
        observation->setProperty("protected3000HzChangeDb",protectedDb);
        observation->setProperty("outside9000HzChangeDb",outsideDb);
        observation->setProperty("disabled3000HzChangeDb",priorDb);
        protectionObservations.add(juce::var(observation));

        // Independent existing SRP1 values plus explicit defaults and protection
        // bytes. Mode changes only the declared magic; all16 values are shared.
        std::array<uint8_t,68> protectedGolden{};
        std::copy(golden.begin(),golden.end(),protectedGolden.begin()); protectedGolden[0]=magic;
        protectedGolden[46]=0x7a; protectedGolden[47]=0x44; // focus1000
        protectedGolden[50]=0x80; protectedGolden[51]=0x3f; // width1
        protectedGolden[58]=0x80; protectedGolden[59]=0x3f; // enabled1
        protectedGolden[62]=0xfa; protectedGolden[63]=0x44; // low2000
        protectedGolden[65]=0x80; protectedGolden[66]=0xbb; protectedGolden[67]=0x45; // high6000
        SpectralProcessor writer(mode);
        for (size_t n=0;n<goldenIds.size();++n) writer.setParameterPlain(goldenIds[n],goldenValues[n]);
        writer.setParameterPlain("delta",1);
        juce::MemoryBlock oldState; writer.getStateInformation(oldState);
        writer.setParameterPlain("protectEnabled",1);
        juce::MemoryBlock newState; writer.getStateInformation(newState);
        SpectralProcessor reader(mode); reader.setStateInformation(protectedGolden.data(),int(protectedGolden.size()));
        juce::MemoryBlock reread; reader.getStateInformation(reread);
        const juce::MemoryBlock expected(protectedGolden.data(),protectedGolden.size());
        check(prefix+"SRP6/7/8 encoder and decoder match independent68byte records",
            writer.stateSaveSucceeded() && newState==expected && reader.stateWasAccepted()
            && reader.stateSaveSucceeded() && reread==expected && protectedEnabled(reader),double(newState.getSize()),68);
        bool wrongModesRejected=true;
        for (const auto otherMode : {Mode::standard,Mode::shortWindow,Mode::bassLong})
            if (otherMode!=mode)
            {
                SpectralProcessor other(otherMode); juce::MemoryBlock before,after;
                other.getStateInformation(before); other.setStateInformation(newState.getData(),int(newState.getSize()));
                other.getStateInformation(after);
                wrongModesRejected &= !other.stateWasAccepted() && before==after;
            }
        check(prefix+"new protection state rejects every other fixed mode without changing controls",wrongModesRejected,0,0);
        reader.setParameterPlain("protectLowHz",100); reader.setParameterPlain("protectHighHz",900);
        reader.setStateInformation(oldState.getData(),int(oldState.getSize())); reader.getStateInformation(reread);
        check(prefix+"old fixed-mode state resets protection and re-encodes exact legacy bytes",
            reader.stateWasAccepted() && !protectedEnabled(reader)
            && floatParameter(reader,"protectLowHz")->get()==2000 && floatParameter(reader,"protectHighHz")->get()==6000
            && reread==oldState,0,0);
    }
    {
        SpectralProcessor state;
        bool legacyReset=true;
        for (const auto& bytes : {juce::MemoryBlock(biasedGolden.data(),biasedGolden.size()),
            juce::MemoryBlock(focusGolden.data(),focusGolden.size())})
        {
            state.setParameterPlain("protectEnabled",1); state.setParameterPlain("protectLowHz",100);
            state.setParameterPlain("protectHighHz",900);
            state.setParameterPlain("stereoLink",37.5f);
            state.setStateInformation(bytes.getData(),int(bytes.getSize()));
            juce::MemoryBlock after; state.getStateInformation(after);
            legacyReset &= state.stateWasAccepted() && !protectedEnabled(state)
                && floatParameter(state,"protectLowHz")->get()==2000 && floatParameter(state,"protectHighHz")->get()==6000
                && floatParameter(state,"stereoLink")->get()==100
                && after==bytes;
        }
        check("SRP2/SRP3 reset protection and retain exact independent legacy golden bytes",legacyReset,0,0);
        state.setParameterPlain("protectEnabled",1);
        juce::MemoryBlock validState; state.getStateInformation(validState);
        bool rejects=true;
        for (const auto [offset,bits] : {std::pair{56,0x3f000000u},std::pair{56,0x7fc00000u},
            std::pair{60,0x7f800000u},std::pair{60,0x41980000u},std::pair{64,0x469c4200u},
            std::pair{60,0x45bb8000u}})
        {
            auto badRecord=validState; auto* bytes=static_cast<uint8_t*>(badRecord.getData());
            for (int n=0;n<4;++n) bytes[offset+n]=uint8_t(bits>>(8*n));
            state.setStateInformation(badRecord.getData(),int(badRecord.getSize()));
            juce::MemoryBlock after; state.getStateInformation(after);
            rejects &= !state.stateWasAccepted() && after==validState;
        }
        check("protection state atomically rejects fractional bool nonfinite out-of-range and crossed bounds",rejects,0,0);
        auto* low=floatParameter(state,"protectLowHz");
        low->setValueNotifyingHost(low->convertTo0to1(7000));
        juce::MemoryBlock attempted=validState; state.getStateInformation(attempted);
        check("ordinary crossed protection automation refuses fresh save and clears stale bytes",
            low->get()>=floatParameter(state,"protectHighHz")->get() && !state.stateSaveSucceeded() && attempted.getSize()==0,double(attempted.getSize()),0);
        low->setValueNotifyingHost(low->convertTo0to1(2000)); state.getStateInformation(attempted);
        check("corrected ordinary protection automation saves fresh exact state",state.stateSaveSucceeded() && attempted==validState,0,0);
    }
    {
        // A settled single tone starts with6dB reduction. One existing hop after
        // enabling protection must multiply its envelope by the original release
        // coefficient; old scheduled PCM remains intact, not reset or muted.
        auto active=std::make_unique<SpectralProcessor>(); auto reference=std::make_unique<SpectralProcessor>();
        configure(*active); configure(*reference); active->prepareToPlay(48000,512); reference->prepareToPlay(48000,512);
        Audio block(2,512),unchanged(2,512); juce::MidiBuffer midi; int cursor=0;
        const auto feed=[&](bool both)
        {
            for (int n=0;n<512;++n)
            {
                const float value=float(.1*std::sin(juce::MathConstants<double>::twoPi*3000*(cursor+n)/48000.));
                block.setSample(0,n,value); block.setSample(1,n,-value);
            }
            unchanged.makeCopyOf(block);
            active->processBlock(block,midi); if (both) reference->processBlock(unchanged,midi);
            cursor+=512;
        };
        for (int n=0;n<80;++n) feed(true);
        const int band=int(std::log(3000./20)/std::log(20000./20)*64);
        const auto before=active->reductionDisplay().cutDb[size_t(band)];
        active->setParameterPlain("protectEnabled",1); feed(true);
        const auto after=active->reductionDisplay().cutDb[size_t(band)];
        const float coefficient=std::exp(float(-512./(48000*100*.001)));
        check("enabling protection releases existing cut by exactly the original one-hop coefficient",
            before>5.9f && after>0 && std::abs(after-before*coefficient)<1e-4f,after-before*coefficient,1e-4);
        check("enabling protection retains old scheduled PCM without history reset or immediate mute",
            outputDifference(block,unchanged)==0 && block.getMagnitude(0,512)>.04f,outputDifference(block,unchanged),0);
        for (int n=0;n<128;++n) feed(false);
        const double remainingDb=20*std::log10(amplitudeHz(block,3000,48000,512)/.1);
        check("protected tone returns to unity after release while PDC remains2048",
            std::abs(remainingDb)<.04 && active->getLatencySamples()==2048,remainingDb,.04);
    }
    juce::Array<juce::var> stereoLinkObservations;
    stereoLinkTests(check,stereoLinkObservations);
    resetTests(check);
    auto *result = new juce::DynamicObject();
    result->setProperty("stereoLinkObservations",juce::var(stereoLinkObservations));
    result->setProperty("stereoLinkClaimLimit","Offline asymmetric stereo, independent mono references, cut-target dB blending, dynamic callback partition and strict state checks. Default old-source PCM comparison is a separate frozen-source check; no acoustic, transparent stereo image or realtime deadline guarantee.");
    result->setProperty("protectionObservations",juce::var(protectionObservations));
    result->setProperty("protectionClaimLimit","Offline48k bin-centred tones, existing hop/release and exact state records only. Protected targets are FFT-bin centres, not a hard-notch filter, continuous-frequency guarantee, acoustic or system-output qualification.");
    result->setProperty("shortWindowProfileObservations", juce::var(shortWindowObservations));
    result->setProperty("shortWindowProfileClaimLimit", "Offline fixed-mode DSP reconstruction, latency, state and bounded synthetic probes only. Short retains the bin gate and neighborhood rules, so frequency spacing and detection/neighborhood Hz scales double. No perceptual equivalence, physical system-output latency or video/gaming qualification.");
    result->setProperty("supersededModelObservations", juce::var(supersededObservations));
    result->setProperty("fixedHzHarmonicObservations", juce::var(harmonicObservations));
    result->setProperty("rateScaledTimingObservations", juce::var(rateTimingObservations));
    result->setProperty("rateScaledTimingClaimLimit", "Offline fixed256 callbacks on this host, after two analysis windows; source generation, allocation and amplitude measurement excluded from process timing. Prepare includes allocation, FFT tables and impulse PDC verification. Timings include preemption; no physical or guaranteed deadline claim.");
    // Observations, not realtime qualification: wall time includes scheduler
    // preemption and excludes input preparation, allocation and initial FFT setup.
    juce::Array<juce::var> timings;
    for (int frames : {64, 128, 256, 512, 1024, 8192})
    {
        auto measured = std::make_unique<SpectralProcessor>();
        configure(*measured); measured->prepareToPlay(48000, frames);
        Audio input(2, frames), output(2, frames); juce::MidiBuffer midi;
        for (int index = 0; index < frames; ++index)
        {
            const float value = .2f * std::sin(float(index) * .19634954f)
                + .006f * std::sin(float(index) * .22702916f);
            input.setSample(0, index, value); input.setSample(1, index, -value);
        }
        std::array<double, 192> durations{}; double sum = 0;
        for (size_t index = 0; index < durations.size() + 32; ++index)
        {
            for (int channel = 0; channel < 2; ++channel)
                output.copyFrom(channel, 0, input, channel, 0, frames);
            const auto begin = juce::Time::getHighResolutionTicks();
            measured->processBlock(output, midi);
            const auto end = juce::Time::getHighResolutionTicks();
            if (index >= 32)
            {
                const double elapsed = 1e6 * juce::Time::highResolutionTicksToSeconds(end - begin);
                durations[index - 32] = elapsed; sum += elapsed;
            }
        }
        std::sort(durations.begin(), durations.end());
        auto* timing = new juce::DynamicObject();
        timing->setProperty("rate", 48000); timing->setProperty("blockSamples", frames);
        timing->setProperty("measuredCallbacks", int(durations.size()));
        timing->setProperty("meanMicroseconds", sum / double(durations.size()));
        timing->setProperty("observedMaximumMicroseconds", durations.back());
        timing->setProperty("observedP99Microseconds", durations[190]);
        timing->setProperty("nominalBlockMicroseconds", 1e6 * frames / 48000.0);
        timing->setProperty("prepared", measured->isPrepared());
        timings.add(juce::var(timing));
        measured->releaseResources();
    }
    result->setProperty("timingObservations", juce::var(timings));
    result->setProperty("timingCpu", juce::SystemStats::getCpuModel());
    result->setProperty("timingPlatform", juce::SystemStats::getOperatingSystemName());
    result->setProperty("timingClaimLimit", "192 observed callbacks per block size on this host, excluding setup/input copying; no scheduler, whole-chain, ARM/mobile or guaranteed deadline bound.");
    result->setProperty("failed", failed);
    result->setProperty("count", cases.size());
    result->setProperty("cases", juce::var(cases));
    result->setProperty("claimLimit", "Synthetic offline DSP checks only; no perceptual equivalence, "
                                      "transparent-audio, CPU deadline, virtual-driver or APO claim.");
    return juce::var(result);
}
} // namespace aura
