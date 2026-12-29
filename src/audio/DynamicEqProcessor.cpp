#include "DynamicEqProcessor.h"
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<float>::is_always_lock_free
              && std::atomic<bool>::is_always_lock_free);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
namespace
{
constexpr std::array<const char*, 9> ids{"frequencyHz", "q", "thresholdDb", "ratio", "rangeDb", "attackMs", "releaseMs", "outputTrimDb", "detectorMode"};
constexpr std::array<const char*, 9> names{"Frequency (Hz)", "Fixed-pole Q", "Threshold (dBFS RMS)", "Ratio",
                                        "Maximum target cut (dB)", "Attack (ms)", "Release (ms)", "Output trim (dB)", "Detector mode"};
constexpr std::array<float, 9> lower{20, .3f, -90, 1, 0, .1f, 10, -24, 0};
constexpr std::array<float, 9> upper{20000, 8, 0, 20, 24, 100, 2000, 0, 1};
constexpr std::array<float, 9> defaults{1000, 1, -24, 4, 0, 10, 100, 0, 0};
constexpr std::array<float, 9> intervals{1, .001f, .01f, .01f, .01f, .01f, .1f, .01f, 1};
constexpr std::array<double, 9> scales{1, 1000, 100, 100, 100, 100, 10, 100, 1};
constexpr std::uint32_t detectorStateMagic = 0x33514544u;
constexpr std::uint32_t trimStateMagic = 0x32514544u;
constexpr std::uint32_t stateMagic = 0x31514544u; // Little-endian bytes DEQ1.
std::array<float, 9> fields(const DynamicEqProcessor::Settings& s) noexcept
{ return {s.frequencyHz, s.q, s.thresholdDb, s.ratio, s.rangeDb, s.attackMs, s.releaseMs, s.outputTrimDb, s.detectorMode}; }
DynamicEqProcessor::Settings fromFields(const std::array<float, 9>& f) noexcept
{ return {f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]}; }
std::uint32_t readLE(const std::uint8_t* p) noexcept
{
    std::uint32_t value = 0;
    for (unsigned n = 0; n < 4; ++n) value |= std::uint32_t(p[n]) << (8 * n);
    return value;
}
void writeLE(std::uint8_t* p, std::uint32_t value) noexcept
{ for (unsigned n = 0; n < 4; ++n) p[n] = std::uint8_t(value >> (8 * n)); }
}
bool DynamicEqProcessor::validSampleRate(double rate) noexcept
{ return std::isfinite(rate) && rate >= minimumSampleRate && rate <= maximumSampleRate; }
bool DynamicEqProcessor::validSettings(const Settings& s) noexcept
{
    const auto values = fields(s);
    for (std::size_t n = 0; n < values.size(); ++n)
        if (!std::isfinite(values[n]) || values[n] < lower[n] || values[n] > upper[n]) return false;
    return s.detectorMode == 0 || s.detectorMode == 1;
}
DynamicEqMorph::Controls DynamicEqProcessor::dynamics(const Settings& s) noexcept
{ return {s.thresholdDb, s.ratio, s.rangeDb, s.attackMs, s.releaseMs, s.detectorMode == 1}; }
DynamicEqProcessor::DynamicEqProcessor()
{
    for (std::size_t n = 0; n < controls.size(); ++n)
    {
        juce::NormalisableRange<float> range(lower[n], upper[n], intervals[n]);
        if (n == 0) range.setSkewForCentre(1000);
        else if (n == 1) range.setSkewForCentre(1);
        else if (n == 3) range.setSkewForCentre(4);
        else if (n == 5) range.setSkewForCentre(10);
        else if (n == 6) range.setSkewForCentre(100);
        addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], range, defaults[n]));
    }
    setLatencySamples(0);
}
DynamicEqProcessor::Settings DynamicEqProcessor::settings() const noexcept
{
    std::array<float, 9> values{};
    for (std::size_t n = 0; n < controls.size(); ++n) values[n] = controls[n]->get();
    const auto raw = fromFields(values);
    if (!validSettings(raw)) return raw;
    // Canonical decimal targets keep state/GUI/audio consistent through JUCE's
    // normalized binary32 parameter roundtrips. Validate before snapping.
    for (std::size_t n = 0; n < values.size(); ++n)
        values[n] = float(std::round(double(values[n]) * scales[n]) / scales[n]);
    return fromFields(values);
}
bool DynamicEqProcessor::setParameterPlain(const juce::String& id, float value)
{
    if (!std::isfinite(value)) return false;
    for (std::size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n]) return false;
            if (n == 8 && value != 0 && value != 1) return false;
            *controls[n] = value; return true;
        }
    return false;
}
void DynamicEqProcessor::clearObservations() noexcept
{
    actualTrim.store(0, std::memory_order_relaxed);
    sourceReduction.store(0, std::memory_order_relaxed);
    destinationReduction.store(0, std::memory_order_relaxed);
    transitioning.store(false, std::memory_order_relaxed); fraction.store(1, std::memory_order_relaxed);
    outputPeak.store(0, std::memory_order_relaxed); outputObserved.store(false, std::memory_order_release);
    peakHoldClear.store(false, std::memory_order_relaxed); outputMeter.reset();
}
void DynamicEqProcessor::publishMorph() noexcept
{
    sourceReduction.store(float(morph.sourceReductionDb()), std::memory_order_relaxed);
    destinationReduction.store(float(morph.destinationReductionDb()), std::memory_order_relaxed);
    transitioning.store(morph.isTransitioning(), std::memory_order_relaxed);
    fraction.store(morph.transitionFraction(), std::memory_order_relaxed);
}
void DynamicEqProcessor::prepareToPlay(double rate, int frames)
{
    releaseResources();
    const auto targets = settings();
    if (frames <= 0 || !validSampleRate(rate) || !validSettings(targets)
        || !morph.prepare(rate, {targets.frequencyHz, targets.q}, dynamics(targets))) return;
    trimSmoothing.reset(rate, .02);
    trimSmoothing.setCurrentAndTargetValue(targets.outputTrimDb);
    actualTrim.store(targets.outputTrimDb, std::memory_order_relaxed);
    failed.store(false, std::memory_order_release);
    publishedRate.store(rate, std::memory_order_release);
}
void DynamicEqProcessor::releaseResources()
{
    publishedRate.store(0, std::memory_order_release); morph.release(); clearObservations(); setLatencySamples(0);
}
void DynamicEqProcessor::reset()
{
    const auto targets = settings(); const auto rate = preparedSampleRate();
    clearObservations();
    const bool restored = rate > 0 && validSettings(targets)
        && morph.prepare(rate, {targets.frequencyHz, targets.q}, dynamics(targets));
    if (restored)
    {
        trimSmoothing.setCurrentAndTargetValue(targets.outputTrimDb);
        actualTrim.store(targets.outputTrimDb, std::memory_order_relaxed);
    }
    failed.store(!restored, std::memory_order_release);
}
void DynamicEqProcessor::fault(juce::AudioBuffer<float>& audio) noexcept
{
    audio.clear(); clearObservations(); failed.store(true, std::memory_order_release);
}
void DynamicEqProcessor::processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const auto targets = settings();
    if (processingFailed() || !isPrepared() || !morph.isPrepared() || audio.getNumChannels() != 2
        || !validSettings(targets) || !morph.setControls(dynamics(targets))
        || !morph.setShape({targets.frequencyHz, targets.q})
        || !morph.process(audio.getWritePointer(0), audio.getWritePointer(1), std::size_t(audio.getNumSamples())))
    { fault(audio); return; }
    publishMorph();
    // Explicit post-dynamics attenuation: detector/GR never sees this gain.
    trimSmoothing.setTargetValue(targets.outputTrimDb);
    if (trimSmoothing.isSmoothing() || trimSmoothing.getCurrentValue() != 0)
    {
        auto* left = audio.getWritePointer(0);
        auto* right = audio.getWritePointer(1);
        const int samples = audio.getNumSamples();
        int n = 0;
        for (; n < samples && trimSmoothing.isSmoothing(); ++n)
        {
            const double gain = std::pow(10., trimSmoothing.getNextValue() / 20);
            left[n] = float(double(left[n]) * gain);
            right[n] = float(double(right[n]) * gain);
        }
        if (n < samples && trimSmoothing.getCurrentValue() != 0)
        {
            const double gain = std::pow(10., trimSmoothing.getCurrentValue() / 20);
            for (; n < samples; ++n)
            {
                left[n] = float(double(left[n]) * gain);
                right[n] = float(double(right[n]) * gain);
            }
        }
    }
    actualTrim.store(float(trimSmoothing.getCurrentValue()), std::memory_order_relaxed);
    if (audio.getNumSamples() > 0)
    {
        if (peakHoldClear.exchange(false, std::memory_order_acq_rel)) outputMeter.clearHold();
        outputMeter.process(audio.getReadPointer(0), audio.getReadPointer(1), std::size_t(audio.getNumSamples()));
        outputPeak.store(outputMeter.valid() ? outputMeter.maximum() : std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
        outputObserved.store(true, std::memory_order_release);
    }
}
double DynamicEqProcessor::getTailLengthSeconds() const
{
    // Fixed IIR bandpass history can emit a decaying residual after input ends.
    // Neither that history nor the detector release has strictly finite support.
    return std::numeric_limits<double>::infinity();
}
void DynamicEqProcessor::getStateInformation(juce::MemoryBlock& state)
{
    stateSaved = false; state.reset(); const auto targets = settings();
    if (!validSettings(targets)) return;
    const bool trimmed = targets.outputTrimDb != 0;
    const bool detector = targets.detectorMode != 0;
    const std::size_t size = detector ? detectorStateSize : trimmed ? stateSize : legacyStateSize;
    std::array<std::uint8_t, detectorStateSize> bytes{};
    writeLE(bytes.data(), detector ? detectorStateMagic : trimmed ? trimStateMagic : stateMagic);
    const auto values = fields(targets);
    for (std::size_t n = 0; n < (detector ? 9u : trimmed ? 8u : 7u); ++n)
        writeLE(bytes.data() + 4 + 4 * n, std::bit_cast<std::uint32_t>(values[n]));
    state.replaceAll(bytes.data(), size); stateSaved = true;
}
void DynamicEqProcessor::setStateInformation(const void* data, int size)
{
    stateAccepted = false;
    if (!data || (size != int(detectorStateSize) && size != int(stateSize) && size != int(legacyStateSize))) return;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    const auto magic = readLE(bytes);
    const bool trimmed = magic == trimStateMagic && size == int(stateSize);
    const bool detector = magic == detectorStateMagic && size == int(detectorStateSize);
    if (!detector && !trimmed && (magic != stateMagic || size != int(legacyStateSize))) return;
    std::array<float, 9> values{}; // Old states explicitly clear newer mode/trim targets.
    for (std::size_t n = 0; n < (detector ? 9u : trimmed ? 8u : 7u); ++n)
        values[n] = std::bit_cast<float>(readLE(bytes + 4 + 4 * n));
    if (!validSettings(fromFields(values))) return;
    for (std::size_t n = 0; n < controls.size(); ++n) *controls[n] = values[n];
    stateAccepted = true;
}
}
