#pragma once
#include "Processors.h"
#include "DynamicEqMorph.h"
#include "TruePeakMeter.h"
#include <array>
#include <atomic>

namespace aura
{
class DynamicEqProcessor final : public EffectBase
{
public:
    struct Settings
    {
        float frequencyHz = 1000, q = 1, thresholdDb = -24, ratio = 4;
        float rangeDb = 0, attackMs = 10, releaseMs = 100;
        float outputTrimDb = 0;
        float detectorMode = 0; // 0: original10ms,1: two5ms POWER stages.
        bool operator==(const Settings&) const = default;
    };
    static constexpr std::size_t legacyStateSize = 32, stateSize = 36, detectorStateSize = 40;
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;
    static bool validSampleRate(double rate) noexcept;
    DynamicEqProcessor();
    const juce::String getName() const override { return "Dynamic EQ"; }
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool setParameterPlain(const juce::String&, float);
    Settings settings() const noexcept;
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    bool processingFailed() const noexcept { return failed.load(std::memory_order_acquire); }
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
    // Independent latest audio-owner observations, not a coherent response snapshot.
    float sourceReductionDb() const noexcept { return sourceReduction.load(std::memory_order_relaxed); }
    float destinationReductionDb() const noexcept { return destinationReduction.load(std::memory_order_relaxed); }
    bool shapeTransitioning() const noexcept { return transitioning.load(std::memory_order_relaxed); }
    double transitionFraction() const noexcept { return fraction.load(std::memory_order_relaxed); }
    float appliedOutputTrimDb() const noexcept { return actualTrim.load(std::memory_order_relaxed); }
    double estimatedOutputPeak() const noexcept { return outputPeak.load(std::memory_order_relaxed); }
    bool hasOutputPeakObservation() const noexcept { return outputObserved.load(std::memory_order_acquire); }
    void requestPeakHoldClear() noexcept { peakHoldClear.store(true, std::memory_order_release); }
    bool peakHoldClearPending() const noexcept { return peakHoldClear.load(std::memory_order_acquire); }
private:
    static bool validSettings(const Settings&) noexcept;
    static DynamicEqMorph::Controls dynamics(const Settings&) noexcept;
    void clearObservations() noexcept;
    void publishMorph() noexcept;
    void fault(juce::AudioBuffer<float>&) noexcept;
    std::array<juce::AudioParameterFloat*, 9> controls{};
    DynamicEqMorph morph;
    juce::SmoothedValue<double> trimSmoothing;
    TruePeakMeter outputMeter;
    std::atomic<double> publishedRate{0}, fraction{1}, outputPeak{0};
    std::atomic<float> sourceReduction{0}, destinationReduction{0}, actualTrim{0};
    std::atomic<bool> transitioning{false}, outputObserved{false}, peakHoldClear{false}, failed{false};
    bool stateAccepted = true, stateSaved = false;
};
}
