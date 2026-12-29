#pragma once
#include "Processors.h"
#include "BandLimitKernel.h"
#include <atomic>

namespace aura
{
class BandLimitProcessor final : public EffectBase
{
public:
    BandLimitProcessor();
    const juce::String getName() const override { return "Band Limit"; }
    BandLimitSettings settings() const noexcept;
    bool setParameterPlain(const juce::String&, float);
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    double getTailLengthSeconds() const override { return std::numeric_limits<double>::infinity(); }
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool isPrepared() const noexcept { return preparedRate.load(std::memory_order_acquire) > 0; }
    double sampleRate() const noexcept { return preparedRate.load(std::memory_order_acquire); }
    bool stateWasAccepted() const noexcept { return accepted; }
    bool stateSaveSucceeded() const noexcept { return saved; }
private:
    std::array<juce::AudioParameterBool*, 2> enabled{};
    std::array<juce::AudioParameterFloat*, 2> frequency{};
    std::array<juce::AudioParameterChoice*, 2> slope{};
    BandLimitKernel kernel;
    std::atomic<double> preparedRate{0};
    bool accepted = true, saved = false;
};
juce::var runBandLimitTests();
} // namespace aura
