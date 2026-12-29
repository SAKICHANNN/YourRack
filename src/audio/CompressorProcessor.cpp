#include "CompressorProcessor.h"

#include <cmath>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<float>::is_always_lock_free
              && std::atomic<bool>::is_always_lock_free);
namespace
{
constexpr std::array<const char *, 8> ids{"thresholdDb", "ratio", "attackMs", "releaseMs", "kneeDb", "makeupDb", "mix", "detectorHighpassHz"};
constexpr std::array<const char *, 8> names{"Threshold (dB)", "Ratio", "Attack (ms)", "Release (ms)",
                                         "Knee (dB)", "Manual makeup (dB)", "Wet mix", "Detector high-pass (Hz)"};
constexpr std::array<float, 8> lower{-72, 1, .1f, 10, 0, 0, 0, 0};
constexpr std::array<float, 8> upper{0, 20, 200, 2000, 24, 12, 1, 300};
constexpr std::array<float, 8> defaults{-18, 2, 10, 150, 6, 0, 1, 0};
constexpr std::array<float, 8> intervals{.01f, .01f, .01f, .1f, .01f, .01f, .001f, 1};
} // namespace

CompressorProcessor::CompressorProcessor()
{
    for (std::size_t n = 0; n < controls.size(); ++n)
    {
        juce::NormalisableRange<float> range(lower[n], upper[n], intervals[n]);
        if (n == 1) range.setSkewForCentre(4);
        else if (n == 2) range.setSkewForCentre(10);
        else if (n == 3) range.setSkewForCentre(150);
        if (n == 7)
        {
            auto display = juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction([](float hz, int) { return hz == 0 ? juce::String("OFF") : juce::String(juce::roundToInt(hz)) + " Hz"; })
                .withValueFromStringFunction([](const juce::String& text) { return text.trim().equalsIgnoreCase("OFF") ? 0.f : text.getFloatValue(); });
            addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], range, defaults[n], display));
        }
        else addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], range, defaults[n]));
    }
    setLatencySamples(0);
}
CompressorProcessor::Settings CompressorProcessor::settings() const noexcept
{
    const Settings raw{controls[0]->get(), controls[1]->get(), controls[2]->get(), controls[3]->get(),
                       controls[4]->get(), controls[5]->get(), controls[6]->get(), controls[7]->get()};
    // JUCE's binary32 interval multiplication can differ by an ULP from the
    // canonical decimal division used by the state codec. Validate first, then
    // expose/process the same values that a save and restore will reproduce.
    return CompressorKernel::validSettings(raw) ? CompressorKernel::canonical(raw) : raw;
}
bool CompressorProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!std::isfinite(value)) return false;
    for (std::size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n]) return false;
            *controls[n] = value;
            return true;
        }
    return false;
}
void CompressorProcessor::prepareToPlay(double sampleRate, int frames)
{
    releaseResources();
    if (frames > 0 && kernel.prepare(settings(), sampleRate))
    {
        failed.store(false, std::memory_order_release);
        publishedRate.store(sampleRate, std::memory_order_release);
    }
}
void CompressorProcessor::releaseResources()
{
    publishedRate.store(0, std::memory_order_release);
    publishedReduction.store(0, std::memory_order_release);
    observedOutput.store(false, std::memory_order_release);
    kernel.release();
    setLatencySamples(0);
}
void CompressorProcessor::reset()
{
    if (kernel.isPrepared()) kernel.setSettings(settings());
    kernel.reset();
    publishedReduction.store(0, std::memory_order_release);
    observedOutput.store(false, std::memory_order_release);
}
void CompressorProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &)
{
    juce::ScopedNoDenormals noDenormals;
    if (processingFailed() || !kernel.isPrepared() || buffer.getNumChannels() != 2 || !kernel.setSettings(settings()))
    {
        buffer.clear();
        publishedReduction.store(0, std::memory_order_release);
        observedOutput.store(false, std::memory_order_release);
        failed.store(true, std::memory_order_release);
        return;
    }
    const bool processed = kernel.process(buffer.getWritePointer(0), buffer.getWritePointer(1),
                                          std::size_t(buffer.getNumSamples()));
    if (!processed)
    {
        publishedReduction.store(0, std::memory_order_release);
        observedOutput.store(false, std::memory_order_release);
        failed.store(true, std::memory_order_release);
    }
    else if (buffer.getNumSamples() > 0)
    {
        publishedReduction.store(float(kernel.lastBlockGainReductionDb()), std::memory_order_release);
        observedOutput.store(true, std::memory_order_release);
    }
}
double CompressorProcessor::getTailLengthSeconds() const
{
    // Silent input produces silent output: there is no audible generated tail.
    // The recursive reduction history is not strictly finite and still affects
    // later input; this conventional zero tail is not a finite-history claim.
    return 0;
}
void CompressorProcessor::getStateInformation(juce::MemoryBlock &destination)
{
    stateSaved = false;
    destination.reset();
    const auto targets = settings();
    if (targets.detectorHighpassHz == 0)
    {
        std::array<std::uint8_t, CompressorKernel::stateSize> bytes{};
        if (!CompressorKernel::encodeState(targets, bytes)) return;
        destination.replaceAll(bytes.data(), bytes.size());
    }
    else
    {
        std::array<std::uint8_t, CompressorKernel::extendedStateSize> bytes{};
        if (!CompressorKernel::encodeState(targets, bytes)) return;
        destination.replaceAll(bytes.data(), bytes.size());
    }
    stateSaved = true;
}
void CompressorProcessor::setStateInformation(const void *data, int size)
{
    stateAccepted = false;
    if (size != int(CompressorKernel::stateSize) && size != int(CompressorKernel::extendedStateSize)) return;
    Settings candidate;
    if (!CompressorKernel::decodeState(data, std::size_t(size), candidate)) return;
    const std::array<float, 8> fields{candidate.thresholdDb, candidate.ratio, candidate.attackMs, candidate.releaseMs,
                                     candidate.kneeDb, candidate.makeupDb, candidate.mix, candidate.detectorHighpassHz};
    for (std::size_t n = 0; n < controls.size(); ++n) *controls[n] = fields[n];
    stateAccepted = true;
}
} // namespace aura
