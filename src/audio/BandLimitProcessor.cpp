#include "BandLimitProcessor.h"

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free);
namespace
{
constexpr std::array<int, 3> slopes{12, 24, 48};
constexpr std::array<const char*, 2> enabledIds{"lowCutEnabled", "highCutEnabled"};
constexpr std::array<const char*, 2> frequencyIds{"lowCutHz", "highCutHz"};
constexpr std::array<const char*, 2> slopeIds{"lowCutSlope", "highCutSlope"};
}
BandLimitProcessor::BandLimitProcessor()
{
    addParameter(enabled[0] = new juce::AudioParameterBool(enabledIds[0], "Low cut enabled", false));
    addParameter(enabled[1] = new juce::AudioParameterBool(enabledIds[1], "High cut enabled", false));
    juce::NormalisableRange<float> range(20, 20000, 1); range.setSkewForCentre(1000);
    addParameter(frequency[0] = new juce::AudioParameterFloat(frequencyIds[0], "Low cut (Hz)", range, 20));
    addParameter(frequency[1] = new juce::AudioParameterFloat(frequencyIds[1], "High cut (Hz)", range, 20000));
    const juce::StringArray choices{"12 dB/oct", "24 dB/oct", "48 dB/oct"};
    addParameter(slope[0] = new juce::AudioParameterChoice(slopeIds[0], "Low cut slope", choices, 0));
    addParameter(slope[1] = new juce::AudioParameterChoice(slopeIds[1], "High cut slope", choices, 0));
    setLatencySamples(0);
}
BandLimitSettings BandLimitProcessor::settings() const noexcept
{
    BandLimitSettings result;
    for (std::size_t i = 0; i < 2; ++i)
    {
        const auto boolean = static_cast<const juce::AudioProcessorParameter*>(enabled[i])->getValue();
        const auto choice = static_cast<const juce::AudioProcessorParameter*>(slope[i])->getValue();
        if (!std::isfinite(boolean) || (boolean != 0 && boolean != 1)
            || !std::isfinite(choice) || choice < 0 || choice > 1)
        { result.lowCutHz = std::numeric_limits<float>::quiet_NaN(); return result; }
        const auto index = std::size_t(std::round(choice * 2));
        if (i == 0) { result.lowCutEnabled = boolean == 1; result.lowCutHz = frequency[i]->get(); result.lowCutSlope = slopes[index]; }
        else { result.highCutEnabled = boolean == 1; result.highCutHz = frequency[i]->get(); result.highCutSlope = slopes[index]; }
    }
    return result;
}
bool BandLimitProcessor::setParameterPlain(const juce::String& id, float value)
{
    if (!std::isfinite(value)) return false;
    for (std::size_t i = 0; i < 2; ++i)
    {
        if (id == enabledIds[i])
        {
            if (value != 0 && value != 1) return false;
            enabled[i]->setValueNotifyingHost(value); return true;
        }
        if (id == frequencyIds[i])
        {
            if (value < 20 || value > 20000 || std::floor(value) != value) return false;
            *frequency[i] = value; return true;
        }
        if (id == slopeIds[i])
        {
            for (std::size_t j = 0; j < slopes.size(); ++j)
                if (value == float(slopes[j])) { slope[i]->setValueNotifyingHost(float(j) / 2); return true; }
            return false;
        }
    }
    return false;
}
void BandLimitProcessor::prepareToPlay(double rate, int frames)
{
    releaseResources();
    if (frames > 0 && kernel.prepare(settings(), rate)) preparedRate.store(rate, std::memory_order_release);
}
void BandLimitProcessor::releaseResources()
{ preparedRate.store(0, std::memory_order_release); kernel.release(); setLatencySamples(0); }
void BandLimitProcessor::reset()
{ if (kernel.isPrepared()) kernel.setSettings(settings()); kernel.reset(); }
void BandLimitProcessor::processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    if (!kernel.isPrepared() || audio.getNumChannels() != 2 || !kernel.setSettings(settings()))
    { audio.clear(); kernel.reset(); return; }
    kernel.process(audio.getWritePointer(0), audio.getWritePointer(1), std::size_t(audio.getNumSamples()));
}
void BandLimitProcessor::getStateInformation(juce::MemoryBlock& bytes)
{
    bytes.reset(); saved = false; std::array<std::uint8_t, BandLimitKernel::stateSize> state{};
    if (!BandLimitKernel::encodeState(settings(), state)) return;
    bytes.replaceAll(state.data(), state.size()); saved = true;
}
void BandLimitProcessor::setStateInformation(const void* data, int size)
{
    accepted = false; BandLimitSettings next;
    if (size != int(BandLimitKernel::stateSize) || !BandLimitKernel::decodeState(data, std::size_t(size), next)) return;
    for (std::size_t i = 0; i < 2; ++i)
    {
        enabled[i]->setValueNotifyingHost((i == 0 ? next.lowCutEnabled : next.highCutEnabled) ? 1.f : 0.f);
        *frequency[i] = i == 0 ? next.lowCutHz : next.highCutHz;
        const auto target = i == 0 ? next.lowCutSlope : next.highCutSlope;
        for (std::size_t j = 0; j < slopes.size(); ++j)
            if (slopes[j] == target) slope[i]->setValueNotifyingHost(float(j) / 2);
    }
    accepted = true;
}
} // namespace aura
