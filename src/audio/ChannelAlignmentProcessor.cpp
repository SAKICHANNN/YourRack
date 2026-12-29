#include "ChannelAlignmentProcessor.h"
#include <cstring>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<float>::is_always_lock_free && std::atomic<juce::int64>::is_always_lock_free);
namespace
{
constexpr std::array<const char *, 4> ids{"leftGainDb", "rightGainDb", "leftDelayMs", "rightDelayMs"};
constexpr std::array<const char *, 4> names{"Left gain (dB)", "Right gain (dB)", "Left delay (ms)", "Right delay (ms)"};
constexpr std::array<float, 4> lower{-24, -24, 0, 0}, upper{6, 6, 20, 20}, intervals{.01f, .01f, .001f, .001f};
constexpr std::array<const char *, 2> boolIds{"leftInvert", "rightInvert"};
}
ChannelAlignmentProcessor::ChannelAlignmentProcessor(bool precision) : precise(precision)
{
    for (std::size_t n = 0; n < controls.size(); ++n)
        addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n],
            juce::NormalisableRange<float>(lower[n], upper[n], intervals[n]), 0));
    addParameter(inversions[0] = new juce::AudioParameterBool(boolIds[0], "Invert left polarity", false));
    addParameter(inversions[1] = new juce::AudioParameterBool(boolIds[1], "Invert right polarity", false));
    // Intentional relative alignment must not be cancelled by graph PDC. Legacy
    // taps add no common latency; the optional FIR's common 64 is set at prepare.
    setLatencySamples(0);
}
ChannelAlignmentProcessor::Settings ChannelAlignmentProcessor::settings() const noexcept
{
    Settings s{controls[0]->get(), controls[1]->get(), controls[2]->get(), controls[3]->get(),
               inversions[0]->get(), inversions[1]->get()};
    for (const auto *control : inversions)
    {
        const auto raw = static_cast<const juce::AudioProcessorParameter *>(control)->getValue();
        if (!std::isfinite(raw) || (raw != 0 && raw != 1))
        { s.leftGainDb = std::numeric_limits<float>::quiet_NaN(); return s; }
    }
    return ChannelAlignmentKernel::validSettings(s) ? ChannelAlignmentKernel::canonical(s) : s;
}
bool ChannelAlignmentProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!std::isfinite(value)) return false;
    for (std::size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n]) return false;
            *controls[n] = value; return true;
        }
    for (std::size_t n = 0; n < inversions.size(); ++n)
        if (id == boolIds[n])
        {
            if (value != 0 && value != 1) return false;
            inversions[n]->setValueNotifyingHost(value); return true;
        }
    return false;
}
void ChannelAlignmentProcessor::prepareToPlay(double rate, int frames)
{
    releaseResources();
    if (frames > 0 && (precise ? fractional.prepare(settings(), rate) : kernel.prepare(settings(), rate)))
    {
        setLatencySamples(precise ? int(fractional.latencyFrames()) : 0);
        publishedRate.store(rate, std::memory_order_release);
    }
}
void ChannelAlignmentProcessor::releaseResources()
{
    clearOutputPeaks();publishedRate.store(0, std::memory_order_release); kernel.release(); fractional.release(); setLatencySamples(0);
}
void ChannelAlignmentProcessor::reset()
{
    clearOutputPeaks();
    if (precise)
    { if (fractional.isPrepared()) fractional.setSettings(settings()); fractional.reset(); }
    else
    { if (kernel.isPrepared()) kernel.setSettings(settings()); kernel.reset(); }
}
void ChannelAlignmentProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &)
{
    juce::ScopedNoDenormals noDenormals;
    if (precise)
    {
        if (!fractional.isPrepared() || buffer.getNumChannels() != 2 || !fractional.setSettings(settings()))
        { buffer.clear(); fractional.reset(); clearOutputPeaks();return; }
        fractional.process(buffer.getWritePointer(0), buffer.getWritePointer(1), std::size_t(buffer.getNumSamples()));
        publishOutputPeaks(buffer);return;
    }
    if (!kernel.isPrepared() || buffer.getNumChannels() != 2 || !kernel.setSettings(settings()))
    { buffer.clear(); kernel.reset();clearOutputPeaks();return; }
    kernel.process(buffer.getWritePointer(0), buffer.getWritePointer(1), std::size_t(buffer.getNumSamples()));
    publishOutputPeaks(buffer);
}
void ChannelAlignmentProcessor::publishOutputPeaks(const juce::AudioBuffer<float>& buffer) noexcept
{
    if(buffer.getNumChannels()!=2 || buffer.getNumSamples()<=0){clearOutputPeaks();return;}
    std::array<float,2> peak{};
    for(int ch=0;ch<2;++ch)for(int n=0;n<buffer.getNumSamples();++n)
    {
        const auto sample=buffer.getSample(ch,n);
        if(!std::isfinite(sample)){clearOutputPeaks();return;}
        peak[size_t(ch)]=juce::jmax(peak[size_t(ch)],std::abs(sample));
    }
    outputPeaks[0].store(peak[0],std::memory_order_relaxed);outputPeaks[1].store(peak[1],std::memory_order_relaxed);
    const float release = AudioPeakEnvelope::releaseFactor(buffer.getNumSamples(), preparedSampleRate());
    displayPeaks[0].update(peak[0], release); displayPeaks[1].update(peak[1], release);
    peakCompletedAt.store(juce::Time::getHighResolutionTicks(),std::memory_order_release);
}
float ChannelAlignmentProcessor::outputSamplePeak(std::size_t channel) const noexcept
{
    if(channel>=2 || !isPrepared())return -1;
    const auto completed=peakCompletedAt.load(std::memory_order_acquire),now=juce::Time::getHighResolutionTicks();
    if(completed<=0 || now<completed || juce::Time::highResolutionTicksToSeconds(now-completed)>.350)return -1;
    // Independent channel readings; not a coherent stereo measurement window.
    return outputPeaks[channel].load(std::memory_order_relaxed);
}
float ChannelAlignmentProcessor::outputDisplayPeak(std::size_t channel) const noexcept
{
    return outputSamplePeak(channel) < 0 ? -1.f : displayPeaks[channel].load();
}
void ChannelAlignmentProcessor::getStateInformation(juce::MemoryBlock &destination)
{
    stateSaved = false; destination.reset();
    std::array<std::uint8_t, ChannelAlignmentKernel::stateSize> bytes{};
    if (!ChannelAlignmentKernel::encodeState(settings(), bytes)) return;
    // Distinct machine identity and state: older integer adapters must reject
    // the precision mode instead of silently rounding its intended delay.
    if (precise) { bytes[0]='F'; bytes[1]='A'; bytes[2]='L'; bytes[3]='1'; }
    destination.replaceAll(bytes.data(), bytes.size()); stateSaved = true;
}
void ChannelAlignmentProcessor::setStateInformation(const void *data, int size)
{
    stateAccepted = false;
    if (size != int(ChannelAlignmentKernel::stateSize)) return;
    if (!data) return;
    std::array<std::uint8_t, ChannelAlignmentKernel::stateSize> state;
    if (precise)
    {
        std::memcpy(state.data(), data, state.size());
        if (state[0]!='F' || state[1]!='A' || state[2]!='L' || state[3]!='1') return;
        state[0]='C'; state[1]='H'; state[2]='N'; state[3]='1'; data=state.data();
    }
    Settings candidate;
    if (!ChannelAlignmentKernel::decodeState(data, std::size_t(size), candidate)) return;
    const std::array<float, 4> fields{candidate.leftGainDb, candidate.rightGainDb, candidate.leftDelayMs, candidate.rightDelayMs};
    for (std::size_t n = 0; n < controls.size(); ++n) *controls[n] = fields[n];
    inversions[0]->setValueNotifyingHost(candidate.leftInvert ? 1.f : 0.f);
    inversions[1]->setValueNotifyingHost(candidate.rightInvert ? 1.f : 0.f);
    stateAccepted = true;
}
} // namespace aura
