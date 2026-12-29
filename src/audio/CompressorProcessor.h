#pragma once

#include "Processors.h"
#include "CompressorKernel.h"
#include <atomic>

namespace aura
{
class CompressorProcessor final : public EffectBase
{
  public:
    using Settings = CompressorSettings;
    CompressorProcessor();
    const juce::String getName() const override { return "Stereo Compressor"; }
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    bool setParameterPlain(const juce::String &id, float value);
    // Raw targets are validated before applying the CMP1 decimal control grid.
    Settings settings() const noexcept;
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    // Maximum smoothed detector reduction in the last complete processed block,
    // before manual makeup/wet mix. It is not a peak ceiling or acoustic meter.
    float gainReductionDb() const noexcept { return publishedReduction.load(std::memory_order_acquire); }
    bool hasOutputObservation() const noexcept { return observedOutput.load(std::memory_order_acquire); }
    // Audio fault is sticky until a successful stopped-owner preparation.
    // Silence is containment, never evidence that a rejected block succeeded.
    bool processingFailed() const noexcept { return failed.load(std::memory_order_acquire); }
    // Lifecycle and state capture/restore belong to the existing owner. Valid
    // restores update parameter targets without resetting the live envelope.
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }

  private:
    std::array<juce::AudioParameterFloat *, 8> controls{};
    CompressorKernel kernel;
    std::atomic<double> publishedRate{0};
    std::atomic<float> publishedReduction{0};
    std::atomic<bool> observedOutput{false}, failed{false};
    bool stateAccepted = true, stateSaved = false;
};
} // namespace aura
