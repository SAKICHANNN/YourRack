#pragma once
#include "Processors.h"
#include "PeakLimiterKernel.h"
#include "TruePeakMeter.h"
#include <atomic>

namespace aura
{
class PeakLimiterProcessor final : public EffectBase
{
public:
    PeakLimiterProcessor();
    const juce::String getName() const override { return "Peak Limiter"; }
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool setParameterPlain(const juce::String&, float);
    PeakLimiterSettings settings() const noexcept;
    bool isPrepared() const noexcept { return publishedRate.load(std::memory_order_acquire) > 0; }
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    float gainReductionDb() const noexcept { return reduction.load(std::memory_order_relaxed); }
    double estimatedOutputPeak() const noexcept { return outputPeak.load(std::memory_order_relaxed); }
    bool hasOutputPeakObservation() const noexcept { return outputObserved.load(std::memory_order_acquire); }
    void requestPeakHoldClear() noexcept { peakHoldClear.store(true, std::memory_order_release); }
    bool peakHoldClearPending() const noexcept { return peakHoldClear.load(std::memory_order_acquire); }
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
private:
    juce::AudioParameterFloat *ceiling = nullptr, *releaseTime = nullptr;
    PeakLimiterKernel kernel;
    TruePeakMeter outputMeter;
    std::atomic<double> publishedRate{0};
    std::atomic<float> reduction{0};
    std::atomic<double> outputPeak{0};
    std::atomic<bool> outputObserved{false};
    std::atomic<bool> peakHoldClear{false};
    bool stateAccepted = true, stateSaved = false;
};
}
