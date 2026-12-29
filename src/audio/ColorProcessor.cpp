#include "ColorProcessor.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace aura
{
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<ColorProcessor::MatchState>::is_always_lock_free);
static_assert(std::atomic<float>::is_always_lock_free,
              "Colour controls require lock-free float atomics");
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "CLR1 requires IEEE754 binary32 floats");
namespace
{
constexpr std::array<const char *, 4> ids{"drive", "bias", "mix", "trim"};
constexpr std::array<const char *, 4> names{"Drive (dB)", "Bias", "Mix", "Output trim (dB)"};
constexpr std::array<float, 4> lower{0, -.5f, 0, -18}, upper{18, .5f, 1, 6};
constexpr uint32_t stateMagic = 0x434c5231u;
// Only the control owner writes a complete tone. During JUCE notifications
// a nested recall must not mark a partially written group as finished.
struct ToneWrite final
{
    explicit ToneWrite(std::atomic<uint64_t>& seq) noexcept : sequence(seq)
    {
        auto prior = seq.load();
        entered = !(prior & 1u) && seq.compare_exchange_strong(prior, prior + 1);
    }
    ~ToneWrite() { if (entered) ++sequence; }
    ToneWrite(const ToneWrite&) = delete;
    std::atomic<uint64_t>& sequence;
    bool entered = false;
};
constexpr size_t stateSize = 24;
constexpr double dbScale = 0.1151292546497022842; // ln(10) / 20
void writeLittleEndian(uint8_t *destination, uint32_t value) noexcept
{
    for (int n = 0; n < 4; ++n)
        destination[n] = static_cast<uint8_t>(value >> (8 * n));
}
uint32_t readLittleEndian(const uint8_t *source) noexcept
{
    uint32_t value = 0;
    for (int n = 0; n < 4; ++n)
        value |= static_cast<uint32_t>(source[n]) << (8 * n);
    return value;
}
bool valid(const std::array<float, 4> &values) noexcept
{
    for (size_t n = 0; n < values.size(); ++n)
        if (!std::isfinite(values[n]) || values[n] < lower[n] || values[n] > upper[n])
            return false;
    return true;
}
} // namespace
ColorProcessor::ColorProcessor(int selectedFactor) : factor(selectedFactor)
{
    for (size_t n = 0; n < controls.size(); ++n)
        addParameter(controls[n] =
            new juce::AudioParameterFloat(ids[n], names[n], lower[n], upper[n], 0));
    for (auto* control : controls) control->addListener(this);
    audioTargets = settings();
}
ColorProcessor::~ColorProcessor()
{
    for (auto* control : controls) control->removeListener(this);
}
bool ColorProcessor::requestLevelMatch() noexcept
{
    auto state = levelMatchState();
    if (state != MatchState::idle && state != MatchState::completed) return false;
    return matchState.compare_exchange_strong(state, MatchState::requested, std::memory_order_acq_rel);
}
bool ColorProcessor::readLevelMatch(LevelMatch& result) const noexcept
{
    if (levelMatchState() != MatchState::completed) return false;
    result = matchResult;
    return true;
}
bool ColorProcessor::levelMatchIsCurrent(const LevelMatch& result) const noexcept
{
    return levelMatchState() == MatchState::completed && result.issue == MatchIssue::none
        && result.generation == parameterGeneration.load(std::memory_order_relaxed)
        && result.parameters == settings();
}
bool ColorProcessor::applyLevelMatch()
{
    LevelMatch result;
    if (!readLevelMatch(result) || !levelMatchIsCurrent(result)) return false;
    auto* trim = controls[3];
    trim->beginChangeGesture();
    trim->setValueNotifyingHost(trim->convertTo0to1(result.targetTrimDb));
    trim->endChangeGesture();
    parameterGeneration.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void ColorProcessor::finishLevelMatch(MatchIssue issue) noexcept
{
    capturing = false;
    if (issue == MatchIssue::none)
    {
        std::array<float, 4> current{};
        if (matchResult.generation != parameterGeneration.load(std::memory_order_relaxed)
            || !readTone(current) || matchResult.parameters != current) issue = MatchIssue::changed;
        else
        {
            matchResult.dryRms = std::sqrt(measuredDry / (2.0 * double(measuredFrames)));
            matchResult.wetRms = std::sqrt(measuredWet / (2.0 * double(measuredFrames)));
            matchResult.peak = measuredPeak;
            if (matchResult.dryRms < 1e-4 || matchResult.wetRms < 1e-4) issue = MatchIssue::silence;
            else
            {
                matchResult.correctionDb = 10.0 * std::log10(measuredDry / measuredWet);
                matchResult.targetTrimDb = float(matchResult.parameters[3] + matchResult.correctionDb);
                if (std::abs(matchResult.correctionDb) > 6.00001) issue = MatchIssue::correctionRange;
                else if (matchResult.targetTrimDb < -18 || matchResult.targetTrimDb > 6) issue = MatchIssue::trimRange;
                else if (measuredPeak * std::exp(matchResult.correctionDb * dbScale) > std::exp(-dbScale)) issue = MatchIssue::headroom;
            }
        }
    }
    matchResult.issue = issue;
    matchState.store(MatchState::completed, std::memory_order_release);
}
void ColorProcessor::measureFrame(double dryEnergy, double wetEnergy, double peak) noexcept
{
    if (!capturing) return;
    if (settleFrames > 0) { --settleFrames; return; }
    measuredDry += dryEnergy; measuredWet += wetEnergy;
    measuredPeak = std::max(measuredPeak, peak);
    if (++measuredFrames == captureFrames) finishLevelMatch(MatchIssue::none);
}
const juce::String ColorProcessor::getName() const
{
    return "Harmonic Color " + juce::String(factor) + "x";
}
std::array<float, 4> ColorProcessor::settings() const noexcept
{
    return {controls[0]->get(), controls[1]->get(), controls[2]->get(), controls[3]->get()};
}
bool ColorProcessor::readTone(std::array<float, 4>& destination) const noexcept
{
    // Sequence and JUCE AudioParameterFloat loads are sequentially consistent.
    // One attempt per block. Keep advancing the existing smoothers on overlap.
    const auto before = toneSequence.load();
    if (before & 1u) return false;
    const auto candidate = settings();
    if (before != toneSequence.load()) return false;
    destination = candidate;
    return true;
}
bool ColorProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!std::isfinite(value)) return false;
    for (size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n]) return false;
            *controls[n] = value;
            return true;
        }
    return false;
}
void ColorProcessor::releaseResources()
{
    ready = false;
    capturing = false;
    matchState.store(MatchState::inactive, std::memory_order_release);
    oversampler.reset();
    scratch.setSize(0, 0);
    for (auto &history : dryHistory) history.clear();
    for (auto &history : paddingHistory) history.fill(0);
    previousResidue.fill(0);
    previousDcOutput.fill(0);
    dryPosition = paddingPosition = 0;
    rate = rawLatency = 0;
    latency = padding = 0;
    setLatencySamples(0);
}
void ColorProcessor::reset() noexcept
{
    // Keep the published result immutable: a UI reader may already be copying
    // it. State and generation invalidate it, including after a later capture.
    matchState.store(MatchState::inactive, std::memory_order_release);
    parameterGeneration.fetch_add(1, std::memory_order_relaxed);
    capturing = false;
    settleFrames = captureFrames = measuredFrames = 0;
    measuredDry = measuredWet = measuredPeak = 0;

    if (ready && oversampler) oversampler->reset();
    scratch.clear();
    for (auto& history : dryHistory) std::fill(history.begin(), history.end(), 0.f);
    for (auto& history : paddingHistory) history.fill(0);
    previousResidue.fill(0);
    previousDcOutput.fill(0);
    dryPosition = paddingPosition = 0;

    readTone(audioTargets);
    const auto& values = audioTargets;
    if (valid(values))
    {
        driveSmoothing.setCurrentAndTargetValue(values[0]);
        biasSmoothing.setCurrentAndTargetValue(values[1]);
        mixSmoothing.setCurrentAndTargetValue(values[2]);
        trimSmoothing.setCurrentAndTargetValue(values[3]);
        lastDrive = values[0]; lastBias = values[1]; lastTrim = values[3];
        curveGain = std::exp(lastDrive * dbScale);
        biasTanh = std::tanh(lastBias);
        trimGain = std::exp(lastTrim * dbScale);
    }
    // Publish requestability only after the processing-owner state is reset.
    matchState.store(ready ? MatchState::idle : MatchState::inactive, std::memory_order_release);
}
void ColorProcessor::prepareToPlay(double sampleRate, int maximumExpectedFrames)
{
    releaseResources();
    readTone(audioTargets);
    const auto& values = audioTargets;
    if ((factor != 4 && factor != 8) || !validSampleRate(sampleRate) || maximumExpectedFrames < 1
        || maximumExpectedFrames > maxFrames || !valid(values)) return;
    try
    {
        auto candidate = std::make_unique<Oversampler>(2);
        candidate->clearOversamplingStages();
        const int stages = factor == 4 ? 2 : 3;
        for (int stage = 0; stage < stages; ++stage)
            candidate->addOversamplingStage(Oversampler::filterHalfBandFIREquiripple,
                stage == 0 ? .03f : .10f, -110.0f + 5.0f * float(stage),
                stage == 0 ? .03f : .10f, -100.0f + 5.0f * float(stage));
        // The default is false; make the no-Thiran contract explicit.
        candidate->setUsingIntegerLatency(false);
        candidate->initProcessing(maxFrames);
        const double measured = candidate->getLatencyInSamples();
        if (!std::isfinite(measured) || measured < 0 || measured > 262144
            || candidate->getOversamplingFactor() != size_t(factor)) return;
        const double roundedLatency = std::ceil(measured);
        const double addedSamples = (roundedLatency - measured) * factor;
        const double wholeAddedSamples = std::round(addedSamples);
        if (std::abs(measured * factor - std::round(measured * factor)) > 1e-9
            || !std::isfinite(addedSamples) || std::abs(addedSamples - wholeAddedSamples) > 1e-9
            || wholeAddedSamples < 0 || wholeAddedSamples >= factor) return;
        const int expectedLatency = factor == 4 ? 131 : 139;
        const double expectedRaw = factor == 4 ? 130.5 : 138.25;
        if (roundedLatency != expectedLatency || measured != expectedRaw) return;
        // All allocation is outside the audio callback. Large callbacks are chunked.
        scratch.setSize(2, maxFrames);
        for (auto &history : dryHistory) history.assign(size_t(expectedLatency), 0);
        oversampler = std::move(candidate);
        latency = expectedLatency;
        rawLatency = measured;
        padding = int(wholeAddedSamples);
        rate = sampleRate;
        dcPole = std::exp(-juce::MathConstants<double>::twoPi * 5.0 / rate);
        driveSmoothing.reset(rate * factor, .015);
        biasSmoothing.reset(rate * factor, .015);
        mixSmoothing.reset(rate, .015);
        trimSmoothing.reset(rate, .015);
        driveSmoothing.setCurrentAndTargetValue(values[0]);
        biasSmoothing.setCurrentAndTargetValue(values[1]);
        mixSmoothing.setCurrentAndTargetValue(values[2]);
        trimSmoothing.setCurrentAndTargetValue(values[3]);
        lastDrive = values[0]; lastBias = values[1]; lastTrim = values[3];
        curveGain = std::exp(lastDrive * dbScale);
        biasTanh = std::tanh(lastBias);
        trimGain = std::exp(lastTrim * dbScale);
        oversampler->reset();
        setLatencySamples(latency);
        ready = true;
        matchState.store(MatchState::idle, std::memory_order_release);
    }
    catch (...)
    {
        // No partially prepared processor can be adopted as a healthy graph.
        releaseResources();
    }
}
double ColorProcessor::residue(double input, double gain, double biasValue) noexcept
{
    if (input == 0) return 0;
    const double z = gain * input;
    const double t = std::tanh(z);
    // Equivalent to t / (gain * (1 + biasValue * t)) - input.
    // Series preserves the tiny cubic correction instead of subtracting near equals.
    double difference = t - z;
    if (std::abs(z) < .001)
    {
        const double z2 = z * z;
        difference = z * z2 * (-1.0 / 3.0 + z2 * (2.0 / 15.0 - 17.0 * z2 / 315.0));
    }
    return (difference - biasValue * z * t) / (gain * (1.0 + biasValue * t));
}
void ColorProcessor::processChunk(juce::AudioBuffer<float> &buffer, int start, int count) noexcept
{
    for (int n = 0; n < count; ++n)
    {
        for (int channel = 0; channel < 2; ++channel)
        {
            auto *samples = buffer.getWritePointer(channel) + start;
            if (capturing && !std::isfinite(samples[n])) finishLevelMatch(MatchIssue::nonfinite);
            const float input = std::isfinite(samples[n]) ? samples[n] : 0;
            scratch.setSample(channel, n, double(input));
            samples[n] = dryHistory[size_t(channel)][dryPosition];
            dryHistory[size_t(channel)][dryPosition] = input;
        }
        dryPosition = (dryPosition + 1) % size_t(latency);
    }
    auto block = juce::dsp::AudioBlock<double>(scratch).getSubBlock(0, size_t(count));
    const juce::dsp::AudioBlock<const double> source(block);
    auto up = oversampler->processSamplesUp(source);
    for (size_t n = 0; n < up.getNumSamples(); ++n)
    {
        const double drive = driveSmoothing.getNextValue(), bias = biasSmoothing.getNextValue();
        if (drive != lastDrive) { lastDrive = drive; curveGain = std::exp(drive * dbScale); }
        if (bias != lastBias) { lastBias = bias; biasTanh = std::tanh(bias); }
        for (size_t channel = 0; channel < 2; ++channel)
        {
            auto &sample = up.getChannelPointer(channel)[n];
            double wet = residue(sample, curveGain, biasTanh);
            if (!std::isfinite(wet)) wet = 0;
            if (padding > 0)
            {
                const double previous = paddingHistory[channel][paddingPosition];
                paddingHistory[channel][paddingPosition] = wet;
                wet = previous;
            }
            sample = wet;
        }
        if (padding > 0) paddingPosition = (paddingPosition + 1) % size_t(padding);
    }
    oversampler->processSamplesDown(block);
    for (int n = 0; n < count; ++n)
    {
        const double mix = mixSmoothing.getNextValue(), trim = trimSmoothing.getNextValue();
        if (trim != lastTrim) { lastTrim = trim; trimGain = std::exp(trim * dbScale); }
        double frameDry = 0, frameWet = 0, framePeak = 0;
        for (size_t channel = 0; channel < 2; ++channel)
        {
            const double wet = block.getChannelPointer(channel)[n];
            // Unity gain at Nyquist, zero at DC; only the nonlinear correction is filtered.
            double dc = .5 * (1.0 + dcPole) * (wet - previousResidue[channel])
                + dcPole * previousDcOutput[channel];
            if (!std::isfinite(dc)) dc = 0;
            previousResidue[channel] = std::isfinite(wet) ? wet : 0;
            previousDcOutput[channel] = dc;
            const double dry = double(buffer.getSample(int(channel), start + n));
            const double output = trimGain * (dry + mix * dc);
            // Malformed/extreme float input must not create NaN/Inf at the plugin boundary.
            const bool representable = std::isfinite(output)
                && std::abs(output) <= double(std::numeric_limits<float>::max());
            const float finalOutput = representable ? float(output) : 0;
            if (capturing && !representable) finishLevelMatch(MatchIssue::nonfinite);
            buffer.setSample(int(channel), start + n, finalOutput);
            if (capturing)
            {
                frameDry += dry * dry; frameWet += double(finalOutput) * finalOutput;
                framePeak = std::max(framePeak, std::abs(double(finalOutput)));
            }
        }
        measureFrame(frameDry, frameWet, framePeak);
    }
}
void ColorProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &)
{
    juce::ScopedNoDenormals noDenormals;
    const bool stable = readTone(audioTargets);
    const auto& values = audioTargets;
    if (!ready || buffer.getNumChannels() != 2 || !valid(values))
    {
        buffer.clear();
        return;
    }
    if (stable && levelMatchState() == MatchState::requested)
    {
        matchResult = {};
        matchResult.generation = parameterGeneration.load(std::memory_order_relaxed);
        matchResult.parameters = values;
        settleFrames = int64_t(std::ceil(rate * .5)) + 2 * latency;
        captureFrames = int64_t(std::round(rate)); measuredFrames = 0;
        measuredDry = measuredWet = measuredPeak = 0; capturing = true;
        matchState.store(MatchState::measuring, std::memory_order_release);
    }
    if (capturing && (matchResult.generation != parameterGeneration.load(std::memory_order_relaxed)
        || matchResult.parameters != values)) finishLevelMatch(MatchIssue::changed);
    driveSmoothing.setTargetValue(values[0]);
    biasSmoothing.setTargetValue(values[1]);
    mixSmoothing.setTargetValue(values[2]);
    trimSmoothing.setTargetValue(values[3]);
    for (int start = 0; start < buffer.getNumSamples();)
    {
        const int count = std::min(maxFrames, buffer.getNumSamples() - start);
        processChunk(buffer, start, count);
        start += count;
    }
}
double ColorProcessor::getTailLengthSeconds() const
{
    // IIR decay to -120 dB plus the FIR support; not a mathematically finite IIR tail.
    return rate > 0 ? 2.0 * latency / rate + std::log(1e6) / (juce::MathConstants<double>::twoPi * 5) : 0;
}
void ColorProcessor::getStateInformation(juce::MemoryBlock &destination)
{
    stateSaved = false;
    destination.reset();
    const auto values = settings();
    if ((factor != 4 && factor != 8) || !valid(values)) return;
    destination.setSize(stateSize);
    auto *bytes = static_cast<uint8_t *>(destination.getData());
    writeLittleEndian(bytes, stateMagic);
    writeLittleEndian(bytes + 4, uint32_t(factor));
    for (size_t n = 0; n < values.size(); ++n)
        writeLittleEndian(bytes + 8 + 4 * n, std::bit_cast<uint32_t>(values[n]));
    stateSaved = true;
}
void ColorProcessor::initialiseToneComparison()
{
    if (toneBanksInitialised) return;
    toneBanks[0] = toneBanks[1] = settings();
    toneBank = 0; toneBanksInitialised = true;
}
int ColorProcessor::toneComparisonSelection()
{
    initialiseToneComparison(); return toneBank;
}
bool ColorProcessor::selectToneComparison(int bank, std::optional<float> previousWetMix)
{
    if (bank < 0 || bank > 1 || (toneSequence.load() & 1u)) return false;
    initialiseToneComparison();
    if (bank == toneBank) return true;
    auto outgoing = settings();
    if (previousWetMix) outgoing[2] = *previousWetMix;
    if (!valid(outgoing) || !valid(toneBanks[size_t(bank)])) return false;
    const ToneWrite group(toneSequence);
    if (!group.entered) return false;
    overwrittenTone.reset();
    toneBanks[size_t(toneBank)] = outgoing;
    toneBank = bank;
    for (size_t n = 0; n < controls.size(); ++n)
    {
        auto* parameter = controls[n];
        parameter->beginChangeGesture();
        parameter->setValueNotifyingHost(parameter->convertTo0to1(toneBanks[size_t(bank)][n]));
        parameter->endChangeGesture();
    }
    return true;
}
bool ColorProcessor::toneComparisonDiffers(std::optional<float> wetMix)
{
    initialiseToneComparison();
    auto current = settings();
    if (wetMix) current[2] = *wetMix;
    return valid(current) && current != toneBanks[size_t(1 - toneBank)];
}
void ColorProcessor::copyToneComparison(std::optional<float> wetMix)
{
    initialiseToneComparison();
    auto current = settings();
    if (wetMix) current[2] = *wetMix;
    auto& other = toneBanks[size_t(1 - toneBank)];
    if (!valid(current) || other == current) return;
    overwrittenTone = other;
    other = current;
}
bool ColorProcessor::undoToneCopy() noexcept
{
    if (!overwrittenTone) return false;
    toneBanks[size_t(1 - toneBank)] = *overwrittenTone;
    overwrittenTone.reset();
    return true;
}
bool ColorProcessor::copyTuningFrom(const ColorProcessor& source)
{
    if (isPrepared() || factor == source.factor || (factor != 4 && factor != 8)
        || (source.factor != 4 && source.factor != 8)) return false;
    // CLR1 is specific to the original factor and holds only the current
    // controls. Preserve the owner's in-memory comparison separately.
    std::array<float, 4> current{};
    if (!source.readTone(current) || !valid(current)) return false;
    const int selected = source.toneBanksInitialised ? source.toneBank : 0;
    auto banks = source.toneBanksInitialised ? source.toneBanks : std::array{current, current};
    banks[size_t(selected)] = current;
    if (!valid(banks[size_t(1 - selected)]) || (source.overwrittenTone && !valid(*source.overwrittenTone)))
        return false;
    for (size_t n = 0; n < controls.size(); ++n)
    {
        if (source.controls[n]->getParameterID() != controls[n]->getParameterID()) return false;
        *controls[n] = current[n];
        if (std::bit_cast<uint32_t>(controls[n]->get()) != std::bit_cast<uint32_t>(current[n])) return false;
    }
    toneBanks = banks;
    toneBank = selected;
    toneBanksInitialised = true;
    overwrittenTone = source.overwrittenTone;
    return true;
}
void ColorProcessor::setStateInformation(const void *data, int size)
{
    // Restore belongs to the owner's stopped/main-thread lifecycle. Validate the
    // complete payload before writing any control; no partial adoption on errors.
    stateAccepted = false;
    if (!data || size != int(stateSize) || (factor != 4 && factor != 8)) return;
    const auto *bytes = static_cast<const uint8_t *>(data);
    if (readLittleEndian(bytes) != stateMagic || readLittleEndian(bytes + 4) != uint32_t(factor)) return;
    std::array<float, 4> values{};
    for (size_t n = 0; n < values.size(); ++n)
        values[n] = std::bit_cast<float>(readLittleEndian(bytes + 8 + 4 * n));
    if (!valid(values)) return;
    const ToneWrite group(toneSequence);
    if (!group.entered) return;
    for (size_t n = 0; n < values.size(); ++n) *controls[n] = values[n];
    toneBanksInitialised = false;
    overwrittenTone.reset();
    stateAccepted = true;
}
} // namespace aura
