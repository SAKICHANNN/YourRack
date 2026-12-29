#include "audio/ColorProcessor.h"
#include "audio/IntuitiveProcessor.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <vector>

namespace aura
{
juce::var runColorResetTests(); // Focused entry, also included in the regular suite below.
juce::var runIntuitivePendingResetTests();
namespace
{
using Audio = juce::AudioBuffer<float>;
using Complex = std::complex<double>;
constexpr double twoPi = juce::MathConstants<double>::twoPi;
// Frozen before the first product numerical run. Coherent, unwindowed periods.
// Single: all true non-DC in-band harmonics consist only of the fundamental.
// Dual: true continuous-time frequencies are multiples of gcd(1269,1515)=3.
// Its alias masks are not multiples of 3, hence cannot be legitimate IMD bins.
constexpr int period = 4096;
constexpr std::array<int, 3> singleBins{1269, 1515, 1761}; // .3098/.3699/.4299 Fs
constexpr std::array<int, 3> singleAliasBins{289, 449, 1187}; // folded third
constexpr std::array<int, 2> dualBins{1269, 1515};
constexpr std::array<int, 3> dualImdBins{246, 1023, 1761}; // difference/2f1-f2/2f2-f1
constexpr std::array<int, 3> dualAliasBins{1312, 43, 203}; // f1+f2/2f1+f2/f1+2f2 folded
constexpr std::array<int, 6> dualMask{246, 1023, 1761, 1312, 43, 203};
constexpr std::array<const char *, 4> controlIds{"drive", "bias", "mix", "trim"};
constexpr std::array<int, 8> variableBlocks{1, 127, 8192, 3, 509, 64, 4096, 31};

// Independent analytical formula: never calls the production curve or filters.
// This version deliberately uses the offset/slope formulation, not tanh addition.
struct ReferenceCurve
{
    explicit ReferenceCurve(double drive, double selectedBias)
        : gain(std::pow(10.0, drive / 20.0)), bias(selectedBias), zero(std::tanh(bias)),
          slope(gain * (1.0 - zero * zero)) {}
    double operator()(double input) const
    {
        return (std::tanh(gain * input + bias) - zero) / slope;
    }
    double gain, bias, zero, slope;
};
// Independent steady-state transfer of the documented 5 Hz residual DC filter.
Complex dcResponse(int bin, double rate)
{
    const double pole = std::exp(-twoPi * 5.0 / rate);
    const Complex z = std::polar(1.0, -twoPi * bin / period);
    return .5 * (1.0 + pole) * (1.0 - z) / (1.0 - pole * z);
}
double db(double amplitude)
{
    return 20.0 * std::log10(std::max(1e-30, amplitude));
}
Complex project(const Audio &audio, int bin)
{
    const int start = audio.getNumSamples() - period;
    Complex value{};
    for (int n = 0; n < period; ++n)
        value += double(audio.getSample(0, start + n))
            * std::polar(1.0, -twoPi * bin * (start + n) / period);
    return value / double(period);
}
// Direct analytic high-rate input, not interpolation of float samples. Projection
// performs ideal periodic band-limiting at the selected bins. 64/128 agreement is
// checked independently; dual observations are explicitly a finite spectral mask.
template <size_t Inputs, size_t Bins>
std::array<Complex, Bins> reference(const ReferenceCurve &curve,
    const std::array<int, Inputs> &inputBins, double amplitude,
    const std::array<int, Bins> &bins, int factor)
{
    const int count = period * factor;
    std::array<Complex, Inputs> inputPhase{}, inputStep{};
    std::array<Complex, Bins> phase{}, step{}, result{};
    for (size_t k = 0; k < Inputs; ++k)
    {
        inputPhase[k] = 1;
        inputStep[k] = std::polar(1.0, twoPi * inputBins[k] / count);
    }
    for (size_t k = 0; k < Bins; ++k)
    {
        phase[k] = 1;
        step[k] = std::polar(1.0, -twoPi * bins[k] / count);
    }
    for (int n = 0; n < count; ++n)
    {
        double input = 0;
        for (size_t k = 0; k < Inputs; ++k)
        {
            input += amplitude * inputPhase[k].imag();
            inputPhase[k] *= inputStep[k];
        }
        const double wet = curve(input) - input;
        for (size_t k = 0; k < Bins; ++k)
        {
            result[k] += wet * phase[k];
            phase[k] *= step[k];
        }
    }
    for (auto &value : result) value /= double(count);
    return result;
}
Audio tone(const std::array<int, 2> &bins, int inputs, double amplitude, int samples,
           float rightScale = 0)
{
    Audio audio(2, samples);
    for (int n = 0; n < samples; ++n)
    {
        double sample = 0;
        for (int k = 0; k < inputs; ++k)
            sample += amplitude * std::sin(twoPi * bins[size_t(k)] * n / period);
        audio.setSample(0, n, float(sample));
        audio.setSample(1, n, rightScale * float(sample));
    }
    return audio;
}
Audio render(ColorProcessor &processor, const Audio &input, double rate, bool variable = true,
             bool wholeCallback = false)
{
    processor.prepareToPlay(rate, ColorProcessor::maxFrames);
    Audio output(input);
    juce::MidiBuffer midi;
    if (wholeCallback)
    {
        processor.processBlock(output, midi);
        return output;
    }
    int offset = 0;
    size_t index = 0;
    while (offset < output.getNumSamples())
    {
        const int count = std::min(variable ? variableBlocks[index++ % variableBlocks.size()] : 256,
                                   output.getNumSamples() - offset);
        std::array<float *, 2> pointers{output.getWritePointer(0, offset), output.getWritePointer(1, offset)};
        Audio view(pointers.data(), 2, count);
        processor.processBlock(view, midi);
        offset += count;
    }
    return output;
}
struct Error
{
    double maximum = 0, rms = 0;
};
Error difference(const Audio &output, const Audio &expected, int delay = 0, double gain = 1)
{
    Error error;
    double squared = 0;
    for (int channel = 0; channel < 2; ++channel)
        for (int n = 0; n < output.getNumSamples(); ++n)
        {
            const double referenceValue = n >= delay ? gain * expected.getSample(channel, n - delay) : 0;
            const double delta = output.getSample(channel, n) - referenceValue;
            error.maximum = std::max(error.maximum, std::abs(delta));
            squared += delta * delta;
        }
    error.rms = std::sqrt(squared / double(2 * output.getNumSamples()));
    return error;
}
bool finite(const Audio &audio)
{
    for (int channel = 0; channel < audio.getNumChannels(); ++channel)
        for (int n = 0; n < audio.getNumSamples(); ++n)
            if (!std::isfinite(audio.getSample(channel, n))) return false;
    return true;
}
juce::AudioParameterFloat *parameter(ColorProcessor &processor, const juce::String &id)
{
    for (auto *candidate : processor.getParameters())
        if (auto *control = dynamic_cast<juce::AudioParameterFloat *>(candidate))
            if (control->paramID == id) return control;
    return nullptr;
}
void configure(ColorProcessor &processor, float drive, float bias, float mix = 1, float trim = 0)
{
    processor.setParameterPlain("drive", drive);
    processor.setParameterPlain("bias", bias);
    processor.setParameterPlain("mix", mix);
    processor.setParameterPlain("trim", trim);
}
struct SingleReference
{
    int bin, aliasBin;
    float drive, bias;
    Complex wetFundamental, directFolded;
    double convergenceRms, referenceFolded;
};
struct DualReference
{
    float drive, bias;
    std::array<Complex, 6> highRate, direct;
    double projectedConvergenceRms;
};
} // namespace
juce::var runColorTests()
{
    juce::Array<juce::var> cases, observations, timings;
    int failed = 0;
    auto check = [&](const juce::String &name, bool passed, const juce::var& metric, double limit)
    {
        auto *item = new juce::DynamicObject();
        item->setProperty("name", name);
        item->setProperty("passed", passed);
        item->setProperty("metric", metric);
        item->setProperty("limit", limit);
        cases.add(juce::var(item));
        if (!passed) ++failed;
    };
    // Compute the independent references once; quality/rate do not change the
    // analytical curve. Apply each rate's documented DC response separately.
    std::vector<SingleReference> singleReferences;
    std::vector<DualReference> dualReferences;
    for (float drive : {6.0f, 12.0f, 18.0f})
        for (float bias : {0.0f, -.5f, .5f})
        {
            const ReferenceCurve curve(drive, bias);
            for (size_t k = 0; k < singleBins.size(); ++k)
            {
                const std::array<int, 1> inputs{singleBins[k]};
                const std::array<int, 2> mask{singleBins[k], singleAliasBins[k]};
                const auto high = reference(curve, inputs, .5, mask, 64);
                const auto higher = reference(curve, inputs, .5, mask, 128);
                const auto direct = reference(curve, inputs, .5, mask, 1);
                const double convergence = std::sqrt(2.0) * std::abs(high[0] - higher[0]);
                const auto label = "Independent single reference k=" + juce::String(inputs[0])
                    + " drive=" + juce::String(drive) + " bias=" + juce::String(bias);
                check(label + " 64x/128x full in-band AC RMS convergence", convergence <= 1e-6,
                      convergence, 1e-6);
                const double folded = 2 * std::abs(higher[1]);
                check(label + " alias mask excludes legitimate components", folded <= 1e-8, folded, 1e-8);
                singleReferences.push_back({inputs[0], mask[1], drive, bias, higher[0], direct[1],
                    convergence, folded});
            }
            const auto high = reference(curve, dualBins, .25, dualMask, 64);
            const auto higher = reference(curve, dualBins, .25, dualMask, 128);
            const auto direct = reference(curve, dualBins, .25, dualMask, 1);
            double squared = 0, aliasMaximum = 0;
            for (size_t k = 0; k < dualMask.size(); ++k)
            {
                squared += 2 * std::norm(high[k] - higher[k]);
                if (k >= 3) aliasMaximum = std::max(aliasMaximum, 2 * std::abs(higher[k]));
            }
            const double convergence = std::sqrt(squared);
            const auto label = "Independent dual reference drive=" + juce::String(drive)
                + " bias=" + juce::String(bias);
            check(label + " finite-mask 64x/128x RMS convergence", convergence <= 1e-6, convergence, 1e-6);
            check(label + " alias masks exclude all legitimate IMD", aliasMaximum <= 1e-8, aliasMaximum, 1e-8);
            dualReferences.push_back({drive, bias, higher, direct, convergence});
        }
    for (int factor : {4, 8})
    {
        const int delay = factor == 4 ? 131 : 139;
        const auto factorLabel = juce::String(factor) + "x: ";
        // CLR1 bytes are independent of the encoder, including the stipulated
        // LE integer magic (bytes 31 52 4c 43), not an assumed ASCII byte sequence.
        std::array<uint8_t, 24> golden{
            0x31, 0x52, 0x4c, 0x43, uint8_t(factor), 0, 0, 0,
            0, 0, 0x40, 0x41, // drive 12
            0, 0, 0x80, 0xbe, // bias -.25
            0, 0, 0, 0x3f,    // mix .5
            0, 0, 0xc0, 0xc0  // trim -6
        };
        ColorProcessor encoded(factor), decoded(factor);
        configure(encoded, 12, -.25f, .5f, -6);
        juce::MemoryBlock saved;
        encoded.getStateInformation(saved);
        const juce::MemoryBlock goldenState(golden.data(), golden.size());
        check(factorLabel + "CLR1 fixed LE golden encoding", encoded.stateSaveSucceeded()
            && saved == goldenState, double(saved.getSize()), 24);
        decoded.setStateInformation(golden.data(), int(golden.size()));
        bool decodedValues = decoded.stateWasAccepted();
        constexpr std::array<float, 4> goldenValues{12, -.25f, .5f, -6};
        for (size_t n = 0; n < controlIds.size(); ++n)
        {
            const auto *control = parameter(decoded, controlIds[n]);
            decodedValues = control && control->get() == goldenValues[n] && decodedValues;
        }
        check(factorLabel + "CLR1 independent golden decoded", decodedValues, decodedValues ? 0 : 1, 0);
        auto reject = [&](const juce::String &label, const void *data, int size)
        {
            juce::MemoryBlock before, after;
            decoded.getStateInformation(before);
            decoded.setStateInformation(data, size);
            decoded.getStateInformation(after);
            check(factorLabel + label, !decoded.stateWasAccepted() && decoded.stateSaveSucceeded()
                && before == after, decoded.stateWasAccepted() ? 1 : 0, 0);
        };
        reject("CLR1 null state rejected without partial adoption", nullptr, 24);
        reject("CLR1 empty state rejected without partial adoption", nullptr, 0);
        reject("CLR1 nonnull empty rejected", golden.data(), 0);
        reject("CLR1 truncated rejected", golden.data(), 23);
        reject("CLR1 trailing bytes rejected", golden.data(), 25);
        auto bad = golden; bad[0] = 0x32;
        reject("CLR2 future magic rejected", bad.data(), 24);
        bad = golden; bad[4] = uint8_t(factor == 4 ? 8 : 4);
        reject("CLR1 wrong fixed quality rejected", bad.data(), 24);
        for (int control = 0; control < 4; ++control)
        {
            bad = golden;
            const size_t at = size_t(8 + 4 * control);
            bad[at] = bad[at + 1] = 0; bad[at + 2] = 0xc0; bad[at + 3] = 0x7f;
            reject("CLR1 NaN control " + juce::String(control) + " rejected", bad.data(), 24);
            bad[at + 2] = 0x80;
            reject("CLR1 infinite control " + juce::String(control) + " rejected", bad.data(), 24);
            bad[at + 2] = 0; bad[at + 3] = 0x43; // 128, outside every range
            reject("CLR1 out-of-range control " + juce::String(control) + " rejected", bad.data(), 24);
        }
        auto *control = parameter(encoded, "drive");
        if (control) control->setValueNotifyingHost(std::numeric_limits<float>::quiet_NaN());
        encoded.getStateInformation(saved);
        check(factorLabel + "fresh capture clears old bytes on invalid normalized parameter",
            control && !std::isfinite(control->get()) && !encoded.stateSaveSucceeded() && saved.getSize() == 0,
            double(saved.getSize()), 0);
        encoded.setParameterPlain("drive", 12);
        encoded.getStateInformation(saved);
        check(factorLabel + "fresh capture recovers after parameter repair",
            encoded.stateSaveSucceeded() && saved == goldenState, double(saved.getSize()), 24);
        decoded.setStateInformation(golden.data(), int(golden.size()));
        const auto recallInput = tone({113, 0}, 1, .5, 12001, -1);
        const auto beforeSaveAudio = render(encoded, recallInput, 48000);
        const auto recalledAudio = render(decoded, recallInput, 48000);
        const auto recallError = difference(recalledAudio, beforeSaveAudio);
        check(factorLabel + "fresh CLR1 instance preserves nondefault nonlinear PCM",
            decoded.stateWasAccepted() && recallError.maximum <= 1e-5 && recallError.rms <= 1e-6,
            recallError.maximum, 1e-5);
        check(factorLabel + "plain parameter validation rejects unknown and invalid values",
            !encoded.setParameterPlain("quality", 8) && !encoded.setParameterPlain("drive", 19)
            && !encoded.setParameterPlain("bias", -.51f) && !encoded.setParameterPlain("mix", -1)
            && !encoded.setParameterPlain("trim", 7)
            && !encoded.setParameterPlain("drive", std::numeric_limits<float>::infinity()), 0, 0);

        for (double rate : {44100.0, 48000.0, 96000.0})
        {
            const auto label = factorLabel + juce::String(int(rate)) + " Hz: ";
            Audio input(2, 22003);
            std::mt19937 random(0x436f6c72);
            std::uniform_real_distribution<float> distribution(-.5f, .5f);
            for (int n = 0; n < input.getNumSamples(); ++n)
            {
                input.setSample(0, n, distribution(random));
                input.setSample(1, n, n == 0 ? -1.0f : distribution(random));
            }
            ColorProcessor neutral(factor);
            const auto out = render(neutral, input, rate);
            const auto error = difference(out, input, delay);
            check(label + "fixed FIR raw/padding/integer latency contract", neutral.isPrepared()
                && neutral.getLatencySamples() == delay && neutral.paddingSamples() == (factor == 4 ? 2 : 6)
                && neutral.rawLatencySamples() == (factor == 4 ? 130.5 : 138.25),
                neutral.getLatencySamples(), delay);
            check(label + "default neutral maximum error with 1..8192 blocks", error.maximum <= 1e-5,
                  error.maximum, 1e-5);
            check(label + "default neutral RMS error", error.rms <= 1e-6, error.rms, 1e-6);
            configure(neutral, 18, .5f, 0);
            const auto dry = render(neutral, input, rate);
            const auto dryError = difference(dry, input, delay);
            check(label + "mix0/trim0 is delayed raw under maximum drive/bias",
                dryError.maximum <= 1e-5 && dryError.rms <= 1e-6, dryError.maximum, 1e-5);
            configure(neutral, 12, -.25f, 1);
            const auto variable = render(neutral, input, rate);
            const auto fixed = render(neutral, input, rate, false);
            const auto whole = render(neutral, input, rate, false, true);
            const auto blockError = difference(variable, fixed);
            const auto chunkError = difference(whole, fixed);
            check(label + "nonlinear output invariant to external block boundaries", blockError.maximum <= 1e-5
                && blockError.rms <= 1e-6, blockError.maximum, 1e-5);
            check(label + "oversized callback chunks preserve history", chunkError.maximum <= 1e-5
                && chunkError.rms <= 1e-6, chunkError.maximum, 1e-5);
            configure(neutral, 12, -.25f, .5f);
            const auto half = render(neutral, input, rate);
            Audio mean(dry);
            for (int channel = 0; channel < 2; ++channel)
                for (int n = 0; n < mean.getNumSamples(); ++n)
                    mean.setSample(channel, n, .5f * (dry.getSample(channel, n) + fixed.getSample(channel, n)));
            const auto mixError = difference(half, mean);
            check(label + "mix .5 is linear combination of aligned dry and full correction",
                mixError.maximum <= 1e-5 && mixError.rms <= 1e-6, mixError.maximum, 1e-5);
            configure(neutral, 12, -.25f, 1, -6);
            const auto trimmed = render(neutral, input, rate);
            const auto *trimControl = parameter(neutral, "trim");
            const double actualTrimGain = std::pow(10.0, double(trimControl ? trimControl->get() : 99) / 20.0);
            const auto trimError = difference(trimmed, fixed, 0, actualTrimGain);
            check(label + "output trim uses actual JUCE plain value", trimControl && trimError.maximum <= 1e-5
                && trimError.rms <= 1e-6, trimError.maximum, 1e-5);

            const int warm = int(std::ceil(rate / period)) * period; // at least 1 s of DC settling
            for (const auto &target : singleReferences)
            {
                ColorProcessor processor(factor);
                configure(processor, target.drive, target.bias);
                const auto signal = tone({target.bin, 0}, 1, .5, warm + period);
                const auto processed = render(processor, signal, rate, false);
                const double folded = 2 * std::abs(project(processed, target.aliasBin));
                const double baseline = 2 * std::abs(target.directFolded * dcResponse(target.aliasBin, rate));
                const double fundamental = 2 * std::abs(project(processed, target.bin));
                const double improvement = db(baseline) - db(folded);
                const auto name = label + "k=" + juce::String(target.bin) + " drive=" + juce::String(target.drive)
                    + " bias=" + juce::String(target.bias);
                check(name + " selected folded third improves direct1x by at least 15 dB",
                    processor.isPrepared() && finite(processed) && improvement >= 15, improvement, 15);
                const Complex expected = (Complex(0, -.25) + target.wetFundamental * dcResponse(target.bin, rate))
                    * std::polar(1.0, -twoPi * target.bin * delay / period);
                const double fundamentalError = std::abs(project(processed, target.bin) - expected)
                    / std::max(1e-15, std::abs(expected));
                // Additional frozen 0.1% check keeps alias reduction from simply
                // erasing the target signal. It is not a full nonlinear null test.
                check(name + " desired fundamental matches independent reference", fundamentalError <= .001,
                      fundamentalError, .001);
                auto *row = new juce::DynamicObject();
                row->setProperty("kind", "single-folded-third"); row->setProperty("factor", factor);
                row->setProperty("rate", rate); row->setProperty("inputBin", target.bin);
                row->setProperty("aliasBin", target.aliasBin); row->setProperty("driveDb", target.drive);
                row->setProperty("bias", target.bias); row->setProperty("foldedDbFS", db(folded));
                row->setProperty("foldedDbC", db(folded) - db(fundamental));
                row->setProperty("direct1xFoldedDbFS", db(baseline)); row->setProperty("improvementDb", improvement);
                row->setProperty("referenceConvergenceRms", target.convergenceRms);
                observations.add(juce::var(row));
            }
            for (const auto &target : dualReferences)
            {
                ColorProcessor processor(factor);
                configure(processor, target.drive, target.bias);
                const auto signal = tone(dualBins, 2, .25, warm + period);
                const auto processed = render(processor, signal, rate, false);
                check(label + "dual finite drive=" + juce::String(target.drive) + " bias=" + juce::String(target.bias),
                      processor.isPrepared() && finite(processed), 0, 0);
                const double carrier = 2 * std::abs(project(processed, dualBins[0]));
                for (size_t k = 0; k < dualMask.size(); ++k)
                {
                    const double magnitude = 2 * std::abs(project(processed, dualMask[k]));
                    const double oracle = 2 * std::abs(target.highRate[k] * dcResponse(dualMask[k], rate));
                    const double baseline = 2 * std::abs(target.direct[k] * dcResponse(dualMask[k], rate));
                    auto *row = new juce::DynamicObject();
                    row->setProperty("kind", k < 3 ? "dual-legitimate-IMD" : "dual-folded-alias");
                    row->setProperty("factor", factor); row->setProperty("rate", rate);
                    row->setProperty("bin", dualMask[k]); row->setProperty("driveDb", target.drive);
                    row->setProperty("bias", target.bias); row->setProperty("dbFS", db(magnitude));
                    row->setProperty("dbC", db(magnitude) - db(carrier)); row->setProperty("referenceDbFS", db(oracle));
                    row->setProperty("direct1xDbFS", db(baseline));
                    row->setProperty("improvementDb", db(baseline) - db(magnitude));
                    observations.add(juce::var(row));
                }
            }
            auto tiny = tone({1515, 0}, 1, 1e-6, warm + period, -1);
            configure(neutral, 18, .5f, 1);
            const auto tinyOutput = render(neutral, tiny, rate, false);
            double squared = 0, energy = 0;
            for (int n = warm; n < tinyOutput.getNumSamples(); ++n)
                for (int channel = 0; channel < 2; ++channel)
                {
                    const double expected = tiny.getSample(channel, n - delay);
                    const double residual = tinyOutput.getSample(channel, n) - expected;
                    squared += residual * residual; energy += expected * expected;
                }
            const double relative = std::sqrt(squared / energy);
            check(label + "-120 dBFS full-mix small-signal relative RMS", relative <= 1e-4, relative, 1e-4);
            auto opposite = tone({113, 0}, 1, .5, 12001, -1);
            configure(neutral, 12, 0, 1);
            const auto oppositeOutput = render(neutral, opposite, rate);
            double polarityError = 0;
            for (int n = 0; n < oppositeOutput.getNumSamples(); ++n)
                polarityError = std::max(polarityError, double(std::abs(oppositeOutput.getSample(0, n)
                    + oppositeOutput.getSample(1, n))));
            check(label + "zero-bias opposite stereo polarity", polarityError <= 1e-5, polarityError, 1e-5);
            const auto oneSide = tone({113, 0}, 1, .5, 12001);
            const auto oneSideOutput = render(neutral, oneSide, rate);
            double crossLeak = 0;
            for (int n = 0; n < oneSideOutput.getNumSamples(); ++n)
                crossLeak = std::max(crossLeak, double(std::abs(oneSideOutput.getSample(1, n))));
            check(label + "per-channel histories do not leak into silent channel", crossLeak == 0, crossLeak, 0);
            configure(neutral, 0, 0, 1);
            const auto zeroDriveFullMix = render(neutral, oneSide, rate);
            const auto zeroDriveDifference = difference(zeroDriveFullMix, oneSide, delay);
            // Frozen before observing this additional case: drive 0 dB still
            // applies tanh at full mix; amplitude .5 must differ by at least .01.
            check(label + "drive0/fullmix is intentionally nonlinear",
                zeroDriveDifference.maximum >= .01, zeroDriveDifference.maximum, .01);
            Audio constant(2, warm + period);
            for (int n = 0; n < constant.getNumSamples(); ++n)
            { constant.setSample(0, n, .25f); constant.setSample(1, n, -.125f); }
            configure(neutral, 18, .5f, 1);
            const auto dc = render(neutral, constant, rate, false);
            double dcError = 0;
            for (int n = warm; n < dc.getNumSamples(); ++n)
                for (int channel = 0; channel < 2; ++channel)
                    dcError = std::max(dcError, std::abs(double(dc.getSample(channel, n))
                        - constant.getSample(channel, n)));
            check(label + "residual DC rejection preserves original input DC", dcError <= 1e-5, dcError, 1e-5);
            neutral.releaseResources();
            Audio unprepared(2, 256); unprepared.clear(); unprepared.setSample(0, 0, 1);
            juce::MidiBuffer midi;
            neutral.processBlock(unprepared, midi);
            check(label + "release leaves fail-closed silence", !neutral.isPrepared()
                && unprepared.getMagnitude(0, 256) == 0, unprepared.getMagnitude(0, 256), 0);
            const auto reprepared = render(neutral, constant, rate, false);
            const auto restartError = difference(reprepared, dc);
            check(label + "reprepare resets every history", neutral.isPrepared() && restartError.maximum <= 1e-5,
                  restartError.maximum, 1e-5);
        }
        ColorProcessor lifecycle(factor);
        for (double invalidRate : {0.0, 7999.0, 384001.0, std::numeric_limits<double>::quiet_NaN()})
        {
            lifecycle.prepareToPlay(48000, 256);
            lifecycle.prepareToPlay(invalidRate, 256);
            check(factorLabel + "invalid prepare does not retain old readiness " + juce::String(invalidRate),
                !lifecycle.isPrepared() && lifecycle.getLatencySamples() == 0, lifecycle.getLatencySamples(), 0);
        }
        for (int size : {0, -1, ColorProcessor::maxFrames + 1})
        {
            lifecycle.prepareToPlay(48000, size);
            check(factorLabel + "invalid prepare size " + juce::String(size), !lifecycle.isPrepared(), 0, 0);
        }
        lifecycle.prepareToPlay(48000, 256);
        Audio abnormal(2, 256); abnormal.clear();
        abnormal.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
        abnormal.setSample(1, 1, std::numeric_limits<float>::infinity());
        abnormal.setSample(0, 2, std::numeric_limits<float>::max());
        abnormal.setSample(1, 3, -std::numeric_limits<float>::max());
        configure(lifecycle, 18, .5f, 1, 6);
        juce::MidiBuffer midi;
        lifecycle.processBlock(abnormal, midi);
        check(factorLabel + "nonfinite/extreme input cannot escape as NaN/Inf", finite(abnormal), 0, 0);

        // Actual parameter changes, including state kept warm while mix=0.
        ColorProcessor hidden(factor), audible(factor);
        configure(hidden, 0, 0, 0); configure(audible, 0, 0, 1);
        hidden.prepareToPlay(48000, 256); audible.prepareToPlay(48000, 256);
        double resumedError = 0, observedJump = 0;
        bool transitionsFinite = true;
        Audio left(2, 256), right(2, 256);
        float previous = 0;
        for (int block = 0; block < 220; ++block)
        {
            if (block == 16) { configure(hidden, 18, .5f, 0); configure(audible, 18, .5f, 1); }
            if (block == 160) hidden.setParameterPlain("mix", 1);
            for (int n = 0; n < 256; ++n)
            {
                const float input = .25f * float(std::sin(twoPi * 31 * (block * 256 + n) / 48000));
                for (int channel = 0; channel < 2; ++channel)
                { left.setSample(channel, n, input); right.setSample(channel, n, input); }
            }
            hidden.processBlock(left, midi); audible.processBlock(right, midi);
            transitionsFinite = transitionsFinite && finite(left) && finite(right);
            for (int n = 0; n < 256; ++n)
            {
                if (block >= 165) resumedError = std::max(resumedError,
                    double(std::abs(left.getSample(0, n) - right.getSample(0, n))));
                if (block == 16 || block == 160) observedJump = std::max(observedJump,
                    double(std::abs(left.getSample(0, n) - previous)));
                previous = left.getSample(0, n);
            }
        }
        check(factorLabel + "drive/bias/mix automation remains finite and smoothed",
            transitionsFinite && observedJump < .01, observedJump, .01);
        check(factorLabel + "mix-zero path keeps nonlinear/filter/DC history warm",
            resumedError <= 1e-5, resumedError, 1e-5);

        // Timing is an observation, never a universal realtime deadline gate.
        for (int frames : {64, 256, 8192})
        {
            ColorProcessor measured(factor); configure(measured, 12, .25f, 1);
            measured.prepareToPlay(48000, frames);
            auto input = tone({113, 0}, 1, .25, frames, -1);
            Audio output(input);
            double total = 0, maximum = 0;
            constexpr int callbacks = 32;
            for (int iteration = 0; iteration < callbacks + 8; ++iteration)
            {
                for (int channel = 0; channel < 2; ++channel)
                    output.copyFrom(channel, 0, input, channel, 0, frames);
                const auto begin = juce::Time::getHighResolutionTicks();
                measured.processBlock(output, midi);
                const double elapsed = 1e6 * juce::Time::highResolutionTicksToSeconds(
                    juce::Time::getHighResolutionTicks() - begin);
                if (iteration >= 8) { total += elapsed; maximum = std::max(maximum, elapsed); }
            }
            auto *row = new juce::DynamicObject(); row->setProperty("factor", factor);
            row->setProperty("rate", 48000); row->setProperty("blockSamples", frames);
            row->setProperty("measuredCallbacks", callbacks); row->setProperty("prepared", measured.isPrepared());
            row->setProperty("meanMicroseconds", total / callbacks); row->setProperty("observedMaximumMicroseconds", maximum);
            timings.add(juce::var(row));
        }
    }
    ColorProcessor unsupported(16);
    unsupported.prepareToPlay(48000, 256);
    juce::MemoryBlock unsupportedState;
    unsupported.getStateInformation(unsupportedState);
    check("unsupported quality cannot prepare or promise a CLR1 state",
        !unsupported.isPrepared() && !unsupported.stateSaveSucceeded() && unsupportedState.getSize() == 0, 0, 0);
    const auto resetReport = runColorResetTests();
    const auto resetChecks = resetReport["checks"];
    for (const auto& row : *resetChecks.getArray())
        check("reset regression: " + row["name"].toString(), bool(row["passed"]), row["metric"], 0);
    const auto pendingResetReport = runIntuitivePendingResetTests();
    const auto pendingResetChecks = pendingResetReport["checks"];
    for (const auto& row : *pendingResetChecks.getArray())
        check("pending wrapper reset: " + row["name"].toString(), bool(row["passed"]), row["metric"], 0);
    auto *result = new juce::DynamicObject();
    result->setProperty("failed", failed); result->setProperty("count", cases.size());
    result->setProperty("cases", juce::var(cases)); result->setProperty("spectralObservations", juce::var(observations));
    result->setProperty("timingObservations", juce::var(timings));
    result->setProperty("timingCpu", juce::SystemStats::getCpuModel());
    result->setProperty("timingPlatform", juce::SystemStats::getOperatingSystemName());
    result->setProperty("referenceScope", "Independent analytical 64x/128x projection: single-tone complete in-band AC reference; dual-tone six fixed bins only, not full-spectrum alias/IMD RMS.");
    result->setProperty("allocationClaimLimit", "Preallocated production paths inspected; no callback allocation counter in this suite. Runtime allocation qualification is separate.");
    result->setProperty("claimLimit", "Synthetic offline numerical/state checks. Folded-third reduction does not prove complete alias removal, device emulation, perceptual quality, ARM/mobile or guaranteed deadlines. Extreme unrepresentable output becomes zero as boundary safety, not a transparent limiter.");
    return juce::var(result);
}
// A focused lifecycle regression entry point. It deliberately does not invoke
// runColorTests(), its spectral projections or its timing observations.
juce::var runColorResetTests()
{
    juce::Array<juce::var> checks;
    int failed = 0;
    const auto check = [&](const juce::String& name, bool passed, double metric = 0.)
    {
        auto* row = new juce::DynamicObject();
        row->setProperty("name", name); row->setProperty("passed", passed);
        row->setProperty("metric", std::isfinite(metric) ? juce::var(metric) : juce::var());
        checks.add(juce::var(row));
        if (!passed) ++failed;
    };
    const auto peak = [](const Audio& audio)
    {
        double value = 0;
        for (int channel = 0; channel < audio.getNumChannels(); ++channel)
            for (int n = 0; n < audio.getNumSamples(); ++n)
                value = std::max(value, std::abs(double(audio.getSample(channel, n))));
        return value;
    };
    const auto bitExact = [](const Audio& a, const Audio& b)
    {
        if (a.getNumChannels() != b.getNumChannels() || a.getNumSamples() != b.getNumSamples()) return false;
        for (int channel = 0; channel < a.getNumChannels(); ++channel)
            for (int n = 0; n < a.getNumSamples(); ++n)
                if (std::bit_cast<uint32_t>(a.getSample(channel, n))
                    != std::bit_cast<uint32_t>(b.getSample(channel, n))) return false;
        return true;
    };
    const auto signal = [](int frames, double rate, bool previous, int offset = 0)
    {
        Audio audio(2, frames);
        for (int n = 0; n < frames; ++n)
        {
            const double t = double(offset + n) / rate;
            audio.setSample(0, n, float(previous
                ? .19 * std::sin(twoPi * 997 * t) + .05 * std::sin(twoPi * 73 * t) + .02
                : .13 * std::cos(twoPi * 617 * t) + .04 * std::sin(twoPi * 2309 * t)));
            audio.setSample(1, n, float(previous
                ? .11 * std::cos(twoPi * 1409 * t) + .025 * std::sin(twoPi * 43 * t) - .015
                : -.17 * std::sin(twoPi * 811 * t) + .03 * std::cos(twoPi * 3251 * t)));
        }
        return audio;
    };
    const auto process = [](juce::AudioProcessor& processor, Audio& audio)
    {
        constexpr std::array<int, 6> partitions{17, 256, 113, 1, 509, 64};
        juce::MidiBuffer midi;
        int offset = 0; size_t partition = 0;
        while (offset < audio.getNumSamples())
        {
            const int count = std::min(partitions[partition++ % partitions.size()], audio.getNumSamples() - offset);
            std::array<float*, 2> pointers{audio.getWritePointer(0, offset), audio.getWritePointer(1, offset)};
            Audio view(pointers.data(), 2, count);
            processor.processBlock(view, midi);
            offset += count;
        }
    };
    const auto set = [](ColorProcessor& processor, const std::array<float, 4>& values)
    {
        bool valid = true;
        for (size_t n = 0; n < values.size(); ++n)
            valid = processor.setParameterPlain(controlIds[n], values[n]) && valid;
        return valid;
    };
    const auto state = [](juce::AudioProcessor& processor)
    {
        juce::MemoryBlock bytes; processor.getStateInformation(bytes); return bytes;
    };
    constexpr std::array<float, 4> initial{3.f, -.10f, .40f, -3.f};
    constexpr std::array<float, 4> active{9.f, .20f, .65f, -1.5f};
    constexpr std::array<float, 4> pending{13.f, .35f, .85f, -.75f};
    // Run the audio callback after Drive and Bias have changed but before
    // Mix and Trim have been written. The reference waits for the full edit.
    for (int factor : {4, 8}) for (bool restore : {false, true})
    {
        ColorProcessor test(factor), reference(factor);
        bool ok = set(test, pending);
        const auto target = state(test);
        ok &= test.selectToneComparison(1) && set(test, initial) && set(reference, initial);
        test.prepareToPlay(48000, 256);
        reference.prepareToPlay(48000, 256);
        const int latency = reference.getLatencySamples();
        int offset = 0;
        double worst = 0;
        const auto compare = [&]
        {
            auto a = signal(256, 48000, true, offset);
            Audio b; b.makeCopyOf(a);
            juce::MidiBuffer midi;
            test.processBlock(a, midi);
            reference.processBlock(b, midi);
            worst = std::max(worst, difference(a, b).maximum);
            ok &= finite(a) && finite(b) && bitExact(a, b) && peak(b) > .01;
            offset += 256;
        };
        for (int i = 0; i < 8; ++i) compare();
        struct MidRecall final : juce::AudioProcessorParameter::Listener
        {
            int calls = 0;
            std::function<void()> render;
            void parameterValueChanged(int, float) override { ++calls; render(); }
            void parameterGestureChanged(int, bool) override {}
        } listener;
        const bool requested = test.requestLevelMatch();
        listener.render = compare;
        auto* bias = parameter(test, "bias");
        if (bias) bias->addListener(&listener);
        if (restore)
        {
            test.setStateInformation(target.getData(), int(target.getSize()));
            ok &= test.stateWasAccepted();
        }
        else ok &= test.selectToneComparison(0);
        if (bias) bias->removeListener(&listener);
        const bool deferred = test.levelMatchState() == ColorProcessor::MatchState::requested;
        reference.setStateInformation(target.getData(), int(target.getSize()));
        for (int i = 0; i < 20; ++i) compare();
        check(juce::String(factor) + (restore ? "x state" : "x A/B") + " recall never renders a partial tone",
            ok && listener.calls == 1 && reference.stateWasAccepted() && state(test) == state(reference)
                && latency > 0 && test.getLatencySamples() == latency, worst);
        check(juce::String(factor) + (restore ? "x state" : "x A/B") + " defers a pending RMS match until the complete tone",
            requested && deferred && test.levelMatchState() == ColorProcessor::MatchState::measuring);
    }
    for (const int factor : {4, 8}) for (const double rate : {44100., 48000., 96000.})
        for (const bool pendingEdit : {false, true})
        {
            const auto label = juce::String(factor) + "x " + juce::String(int(rate))
                + (pendingEdit ? " pending targets: " : " settled targets: ");
            ColorProcessor resetProcessor(factor), fresh(factor);
            bool configured = set(resetProcessor, pendingEdit ? initial : active);
            resetProcessor.prepareToPlay(rate, ColorProcessor::maxFrames);
            auto previous = signal(4096, rate, true);
            process(resetProcessor, previous);
            check(label + "actual unequal stereo warm-up is finite and audible",
                configured && resetProcessor.isPrepared() && finite(previous) && peak(previous) > .01, peak(previous));
            // No processBlock intervenes between these edits and reset. This
            // detects stale smoothing separately from history leaking to zero.
            if (pendingEdit) configured = set(resetProcessor, pending) && configured;
            const auto targets = pendingEdit ? pending : active;
            const auto before = state(resetProcessor);
            const int latency = resetProcessor.getLatencySamples(), padding = resetProcessor.paddingSamples();
            const double rawLatency = resetProcessor.rawLatencySamples();
            resetProcessor.reset();
            const auto after = state(resetProcessor);
            check(label + "reset preserves parameters readiness and fixed quality/PDC",
                configured && before.getSize() == 24 && after == before && resetProcessor.stateSaveSucceeded()
                && resetProcessor.isPrepared() && latency > 0 && resetProcessor.getLatencySamples() == latency
                && resetProcessor.measuredLatencySamples() == latency && resetProcessor.paddingSamples() == padding
                && resetProcessor.rawLatencySamples() == rawLatency && resetProcessor.oversamplingFactor() == factor,
                resetProcessor.getLatencySamples());
            const bool freshConfigured = set(fresh, targets);
            fresh.prepareToPlay(rate, ColorProcessor::maxFrames);
            if (!pendingEdit)
            {
                Audio zero(2, 1024); zero.clear(); Audio freshZero(zero);
                process(resetProcessor, zero); process(fresh, freshZero);
                check(label + "first zero input after reset contains no previous audio",
                    finite(zero) && peak(zero) == 0 && bitExact(zero, freshZero), peak(zero));
            }
            auto probe = signal(4096, rate, false); Audio expected(probe);
            process(resetProcessor, probe); process(fresh, expected);
            const auto error = difference(probe, expected);
            check(label + "new probe is bit-exact to fresh same-target preparation",
                freshConfigured && fresh.isPrepared() && finite(probe) && finite(expected)
                && peak(expected) > .01 && bitExact(probe, expected), error.maximum);
            // Also check repeated reset after fresh input. For pending edits,
            // the preceding probe was the very first post-reset callback.
            resetProcessor.reset();
            Audio zero(2, 1024); zero.clear(); process(resetProcessor, zero);
            check(label + "repeated reset clears all audible histories",
                finite(zero) && peak(zero) == 0, peak(zero));
        }
    {
        ColorProcessor banks(4);
        const bool configured = set(banks, initial);
        banks.prepareToPlay(48000, 256);
        const auto bankA = state(banks);
        const bool selected = banks.toneComparisonSelection() == 0 && banks.selectToneComparison(1);
        const bool changed = set(banks, active); const auto bankB = state(banks);
        auto previous = signal(1024, 48000, true); process(banks, previous); banks.reset();
        check("reset preserves currently selected tone bank and its parameter bytes",
            configured && selected && changed && banks.toneComparisonSelection() == 1 && state(banks) == bankB);
        const bool restoredA = banks.selectToneComparison(0) && state(banks) == bankA;
        check("reset preserves both owner tone banks",
            restoredA && banks.selectToneComparison(1) && state(banks) == bankB);
    }
    // One bounded, ordinary-level capture exercises actual matcher state; no
    // spectral suite or timing loop is needed. Completion is an assertion,
    // rather than silently omitting checks when the fixture did not qualify.
    const auto completeMatch = [&](ColorProcessor& processor)
    {
        for (int offset = 0; offset < 96000 && processor.levelMatchState() != ColorProcessor::MatchState::completed; offset += 512)
        {
            auto input = signal(512, 48000, true, offset); process(processor, input);
            if (!finite(input)) return false;
        }
        return processor.levelMatchState() == ColorProcessor::MatchState::completed;
    };
    for (const auto pendingState : {ColorProcessor::MatchState::requested, ColorProcessor::MatchState::measuring})
    {
        ColorProcessor matcher(4); const bool configured = set(matcher, active);
        matcher.prepareToPlay(48000, 512);
        const bool requested = matcher.requestLevelMatch();
        if (pendingState == ColorProcessor::MatchState::measuring)
        { auto input = signal(512, 48000, true); process(matcher, input); }
        const auto label = pendingState == ColorProcessor::MatchState::requested ? juce::String("requested match: ") : juce::String("measuring match: ");
        check(label + "fixture reached actual pending matcher state",
            configured && requested && matcher.levelMatchState() == pendingState);
        matcher.reset(); ColorProcessor::LevelMatch stale;
        check(label + "reset cancels pending capture and disallows result application",
            matcher.levelMatchState() == ColorProcessor::MatchState::idle
            && !matcher.readLevelMatch(stale) && !matcher.applyLevelMatch());
        Audio zero(2, 1024); zero.clear(); process(matcher, zero);
        check(label + "capture stays cancelled after processing resumes",
            matcher.levelMatchState() == ColorProcessor::MatchState::idle && finite(zero) && peak(zero) == 0, peak(zero));
        check(label + "owner can request a new capture after reset", matcher.requestLevelMatch());
    }
    {
        ColorProcessor matcher(4); const bool configured = set(matcher, active);
        matcher.prepareToPlay(48000, 512);
        const bool requested = matcher.requestLevelMatch(), completed = completeMatch(matcher);
        ColorProcessor::LevelMatch old;
        const bool hadResult = matcher.readLevelMatch(old);
        check("completed match: fixture has a valid positive-energy result",
            configured && requested && completed && hadResult && old.issue == ColorProcessor::MatchIssue::none
            && old.dryRms > 0 && old.wetRms > 0 && std::isfinite(old.correctionDb) && matcher.levelMatchIsCurrent(old), old.dryRms);
        matcher.reset(); ColorProcessor::LevelMatch unavailable;
        check("completed match: reset invalidates the published result and copied result",
            matcher.levelMatchState() == ColorProcessor::MatchState::idle && !matcher.readLevelMatch(unavailable)
            && !matcher.levelMatchIsCurrent(old) && !matcher.applyLevelMatch());
        const bool newRequested = matcher.requestLevelMatch(), newCompleted = completeMatch(matcher);
        ColorProcessor::LevelMatch current;
        check("completed match: a new capture qualifies without reviving an old result",
            newRequested && newCompleted && matcher.readLevelMatch(current)
            && current.issue == ColorProcessor::MatchIssue::none && matcher.levelMatchIsCurrent(current)
            && !matcher.levelMatchIsCurrent(old));
    }
    for (const double rate : {44100., 48000., 96000.})
    {
        const auto label = juce::String("Intuitive warmth ") + juce::String(int(rate)) + ": ";
        auto resetProcessor = std::make_unique<IntuitiveProcessor>(), fresh = std::make_unique<IntuitiveProcessor>();
        const bool configured = resetProcessor->setParameterPlain("warmth", .8f) && fresh->setParameterPlain("warmth", .8f);
        resetProcessor->prepareToPlay(rate, 8192); fresh->prepareToPlay(rate, 8192);
        auto previous = signal(4096, rate, true); process(*resetProcessor, previous);
        check(label + "real wrapper warm-up is finite active and healthy",
            configured && resetProcessor->isPrepared() && !resetProcessor->processingFailed()
            && finite(previous) && peak(previous) > .01, peak(previous));
        const auto before = state(*resetProcessor); const int latency = resetProcessor->getLatencySamples();
        resetProcessor->reset();
        check(label + "reset retains IVP1 targets rate readiness and latency",
            before.getSize() == IntuitiveKernel::stateSize && state(*resetProcessor) == before
            && resetProcessor->isPrepared() && resetProcessor->preparedSampleRate() == rate
            && resetProcessor->getLatencySamples() == latency && latency > 0 && !resetProcessor->processingFailed(), latency);
        Audio zero(2, 1024); zero.clear(); Audio freshZero(zero);
        process(*resetProcessor, zero); process(*fresh, freshZero);
        check(label + "reset stops previous dry PCM and colour tail on zero input",
            finite(zero) && peak(zero) == 0 && bitExact(zero, freshZero), peak(zero));
        auto probe = signal(4096, rate, false); Audio expected(probe);
        process(*resetProcessor, probe); process(*fresh, expected);
        check(label + "new probe is bit-exact to fresh same-target wrapper",
            finite(probe) && finite(expected) && peak(expected) > .01 && bitExact(probe, expected)
            && !resetProcessor->processingFailed() && !fresh->processingFailed(), difference(probe, expected).maximum);
    }
    {
        auto fault = std::make_unique<IntuitiveProcessor>(); fault->setParameterPlain("warmth", .8f);
        fault->prepareToPlay(48000, 256);
        Audio invalid(2, 256); invalid.clear(); invalid.setSample(1, 255, std::numeric_limits<float>::quiet_NaN());
        process(*fault, invalid);
        check("Intuitive sticky failure fixture fails closed", fault->processingFailed() && finite(invalid) && peak(invalid) == 0);
        fault->reset(); auto probe = signal(256, 48000, false); process(*fault, probe);
        check("Intuitive healthy-history repair does not heal a sticky failure",
            fault->processingFailed() && finite(probe) && peak(probe) == 0);
    }
    auto* report = new juce::DynamicObject();
    report->setProperty("schema", "aura-color-reset-tests-v1");
    report->setProperty("audioStreamsStarted", false);
    report->setProperty("total", checks.size()); report->setProperty("count", checks.size());
    report->setProperty("failed", failed); report->setProperty("checks", juce::var(checks));
    report->setProperty("scope", "Focused offline production Color4x/8x and Intuitive reset/history/target/matcher checks; no spectral suite, device, timing or allocation-counter claim.");
    return juce::var(report);
}
// Separate from the frozen history-reset cases: the target edit is queued
// immediately before reset, and the first following PCM is the new probe.
juce::var runIntuitivePendingResetTests()
{
    juce::Array<juce::var> checks;
    int failed = 0;
    const auto check = [&](const juce::String& name, bool passed, double metric = 0.)
    {
        auto* row = new juce::DynamicObject();
        row->setProperty("name", name); row->setProperty("passed", passed);
        row->setProperty("metric", std::isfinite(metric) ? juce::var(metric) : juce::var());
        checks.add(juce::var(row));
        if (!passed) ++failed;
    };
    const auto signal = [](double rate, bool previous)
    {
        Audio audio(2, 4096);
        for (int n = 0; n < audio.getNumSamples(); ++n)
        {
            const double t = double(n) / rate;
            audio.setSample(0, n, float(previous
                ? .19 * std::sin(twoPi * 997 * t) + .03 * std::sin(twoPi * 73 * t) + .02
                : .13 * std::cos(twoPi * 617 * t) + .04 * std::sin(twoPi * 2309 * t)));
            audio.setSample(1, n, float(previous
                ? -.14 * std::cos(twoPi * 1877 * t) + .04 * std::sin(twoPi * 151 * t) - .015
                : -.17 * std::sin(twoPi * 811 * t) + .03 * std::cos(twoPi * 3251 * t)));
        }
        return audio;
    };
    const auto process = [](IntuitiveProcessor& processor, Audio& audio)
    {
        constexpr std::array<int, 6> partitions{17, 256, 113, 1, 509, 64};
        juce::MidiBuffer midi;
        int offset = 0; size_t partition = 0;
        while (offset < audio.getNumSamples())
        {
            const int count = std::min(partitions[partition++ % partitions.size()], audio.getNumSamples() - offset);
            std::array<float*, 2> pointers{audio.getWritePointer(0, offset), audio.getWritePointer(1, offset)};
            Audio view(pointers.data(), 2, count);
            processor.processBlock(view, midi);
            offset += count;
        }
    };
    const auto bitExact = [](const Audio& a, const Audio& b)
    {
        if (a.getNumChannels() != b.getNumChannels() || a.getNumSamples() != b.getNumSamples()) return false;
        for (int channel = 0; channel < a.getNumChannels(); ++channel)
            for (int n = 0; n < a.getNumSamples(); ++n)
                if (std::bit_cast<uint32_t>(a.getSample(channel, n))
                    != std::bit_cast<uint32_t>(b.getSample(channel, n))) return false;
        return true;
    };
    constexpr std::array<std::array<float, 2>, 3> transitions{{{0.f, .8f}, {.8f, .2f}, {.8f, 0.f}}};
    for (const double rate : {44100., 48000., 96000.}) for (const auto& transition : transitions)
    {
        const auto label = juce::String(int(rate)) + " warmth " + juce::String(double(transition[0]), 1)
            + " -> " + juce::String(double(transition[1]), 1) + ": ";
        auto resetProcessor = std::make_unique<IntuitiveProcessor>(), fresh = std::make_unique<IntuitiveProcessor>();
        const bool configured = resetProcessor->setParameterPlain("warmth", transition[0])
            && fresh->setParameterPlain("warmth", transition[1]);
        resetProcessor->prepareToPlay(rate, 8192); fresh->prepareToPlay(rate, 8192);
        auto previous = signal(rate, true); process(*resetProcessor, previous);
        const int latency = resetProcessor->getLatencySamples();
        check(label + "unequal previous audio is finite audible and prepared",
            configured && resetProcessor->isPrepared() && fresh->isPrepared()
            && resetProcessor->preparedSampleRate() == rate && fresh->preparedSampleRate() == rate
            && latency > 0 && fresh->getLatencySamples() == latency
            && !resetProcessor->processingFailed() && finite(previous)
            && previous.getMagnitude(0, previous.getNumSamples()) > .01f,
            previous.getMagnitude(0, previous.getNumSamples()));
        // The pending edit is intentionally not delivered by processBlock.
        const bool edited = resetProcessor->setParameterPlain("warmth", transition[1]);
        juce::MemoryBlock beforeReset, afterReset, freshState;
        resetProcessor->getStateInformation(beforeReset);
        resetProcessor->reset();
        resetProcessor->getStateInformation(afterReset); fresh->getStateInformation(freshState);
        check(label + "reset preserves exact final targets state rate health and PDC",
            edited && beforeReset.getSize() == IntuitiveKernel::stateSize
            && afterReset == beforeReset && afterReset == freshState && resetProcessor->stateSaveSucceeded()
            && resetProcessor->isPrepared() && resetProcessor->preparedSampleRate() == rate
            && resetProcessor->getLatencySamples() == latency && !resetProcessor->processingFailed(), latency);
        auto probe = signal(rate, false); Audio expected(probe);
        process(*resetProcessor, probe); process(*fresh, expected);
        check(label + "first post-reset probe is bit-exact to fresh final-target wrapper",
            finite(probe) && finite(expected) && expected.getMagnitude(0, expected.getNumSamples()) > .01f
            && bitExact(probe, expected) && !resetProcessor->processingFailed() && !fresh->processingFailed(),
            difference(probe, expected).maximum);
    }
    auto* report = new juce::DynamicObject();
    report->setProperty("schema", "aura-intuitive-pending-reset-tests-v1");
    report->setProperty("audioStreamsStarted", false);
    report->setProperty("total", checks.size()); report->setProperty("count", checks.size());
    report->setProperty("failed", failed); report->setProperty("checks", juce::var(checks));
    report->setProperty("scope", "Offline real Intuitive pending warmth targets immediately before reset; first new unequal stereo probe against fresh final-target preparation, without washout, devices or a spectral suite.");
    return juce::var(report);
}
} // namespace aura
