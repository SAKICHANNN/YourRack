#pragma once
#include "Processors.h"
#include "CrossfeedKernel.h"
#include <atomic>

namespace aura
{
class CrossfeedProcessor final : public EffectBase
{
  public:
    using Settings = CrossfeedSettings;
    CrossfeedProcessor();
    const juce::String getName() const override { return "Adjustable Crossfeed"; }
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    bool setParameterPlain(const juce::String &id, float value);
    // Valid targets use the canonical XFD1 control precision; invalid raw
    // controls remain invalid for processing/capture to reject.
    Settings settings() const noexcept;
    static double directMagnitude(const Settings &s) noexcept { return CrossfeedKernel::directMagnitude(s); }
    static double crossMagnitude(const Settings &s, double rate, double hz) noexcept
    { return CrossfeedKernel::crossMagnitude(s, rate, hz); }
    static std::complex<double> crossResponse(const Settings &s, double rate, double hz) noexcept
    { return CrossfeedKernel::crossResponse(s, rate, hz); }
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    // State capture/restore and lifecycle methods belong to the stopped owner.
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }

  private:
    std::array<juce::AudioParameterFloat *, 4> controls{};
    CrossfeedKernel kernel;
    std::atomic<double> publishedRate{0};
    bool stateAccepted = true, stateSaved = false;
};
juce::var runCrossfeedTests();
} // namespace aura
