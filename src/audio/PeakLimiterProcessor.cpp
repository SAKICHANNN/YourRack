#include "PeakLimiterProcessor.h"
#include <cmath>
#include <limits>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<float>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
PeakLimiterProcessor::PeakLimiterProcessor()
{
    addParameter(ceiling = new juce::AudioParameterFloat("ceilingDb", "Ceiling (dBFS)", juce::NormalisableRange<float>(-12, 0, .01f), -1));
    addParameter(releaseTime = new juce::AudioParameterFloat("releaseMs", "Release (ms)", juce::NormalisableRange<float>(10, 1000, .1f), 100));
    setLatencySamples(0);
}
PeakLimiterSettings PeakLimiterProcessor::settings() const noexcept { return {ceiling->get(), releaseTime->get()}; }
bool PeakLimiterProcessor::setParameterPlain(const juce::String& id, float value)
{
    if (!std::isfinite(value)) return false;
    if (id == "ceilingDb" && value >= -12 && value <= 0) { *ceiling = value; return true; }
    if (id == "releaseMs" && value >= 10 && value <= 1000) { *releaseTime = value; return true; }
    return false;
}
void PeakLimiterProcessor::prepareToPlay(double rate, int frames)
{
    releaseResources();
    if (frames > 0 && kernel.prepare(settings(), rate))
    { setLatencySamples(int(kernel.latencyFrames())); publishedRate.store(rate, std::memory_order_release); }
}
void PeakLimiterProcessor::releaseResources()
{
    peakHoldClear.store(false, std::memory_order_relaxed);
    publishedRate.store(0, std::memory_order_release); reduction.store(0, std::memory_order_relaxed);
    outputObserved.store(false, std::memory_order_release); outputPeak.store(0, std::memory_order_relaxed); outputMeter.reset();
    kernel.release(); setLatencySamples(0);
}
void PeakLimiterProcessor::reset()
{
    peakHoldClear.store(false, std::memory_order_relaxed);
    if (kernel.isPrepared()) kernel.setSettings(settings());
    kernel.reset(); reduction.store(0, std::memory_order_relaxed);
    outputObserved.store(false, std::memory_order_release); outputPeak.store(0, std::memory_order_relaxed); outputMeter.reset();
}
void PeakLimiterProcessor::processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    if (!kernel.isPrepared() || audio.getNumChannels() != 2 || !kernel.setSettings(settings()))
    { audio.clear(); kernel.reset(); reduction.store(0, std::memory_order_relaxed);
      outputObserved.store(false, std::memory_order_release); outputPeak.store(0, std::memory_order_relaxed); outputMeter.reset(); return; }
    kernel.process(audio.getWritePointer(0), audio.getWritePointer(1), size_t(audio.getNumSamples()));
    reduction.store(kernel.gainReductionDb(), std::memory_order_relaxed);
    if (audio.getNumSamples() > 0)
    {
        if (peakHoldClear.exchange(false, std::memory_order_acq_rel)) outputMeter.clearHold();
        outputMeter.process(audio.getReadPointer(0), audio.getReadPointer(1), size_t(audio.getNumSamples()));
        outputPeak.store(outputMeter.valid() ? outputMeter.maximum() : std::numeric_limits<double>::quiet_NaN(), std::memory_order_relaxed);
        outputObserved.store(true, std::memory_order_release);
    }
}
double PeakLimiterProcessor::getTailLengthSeconds() const
{
    const auto rate = preparedSampleRate();
    return rate > 0 ? getLatencySamples() / rate : .003;
}
void PeakLimiterProcessor::getStateInformation(juce::MemoryBlock& state)
{
    stateSaved = false; state.reset();
    std::array<uint8_t, PeakLimiterKernel::stateSize> bytes{};
    if (!PeakLimiterKernel::encodeState(settings(), bytes)) return;
    state.replaceAll(bytes.data(), bytes.size()); stateSaved = true;
}
void PeakLimiterProcessor::setStateInformation(const void* data, int size)
{
    stateAccepted = false; PeakLimiterSettings candidate;
    if (size != int(PeakLimiterKernel::stateSize) || !PeakLimiterKernel::decodeState(data, size_t(size), candidate)) return;
    *ceiling = candidate.ceilingDb; *releaseTime = candidate.releaseMs; stateAccepted = true;
}
}
