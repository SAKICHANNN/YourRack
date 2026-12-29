#pragma once

#include "Processors.h"
#include "IrAssetCodec.h"
#include "IrResampler.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace aura
{
// JUCE graph adapter for the portable four-path convolution core. Construction,
// asset replacement, state restore, prepare and release require one stopped,
// quiescent owner. Rendering owns only the derived core; the original asset is
// immutable until that owner stops rendering. Main-thread live capture may read
// the original asset without reading or resetting any convolution history.
class MatrixIrProcessor final : public EffectBase
{
public:
    static constexpr int maxFrames = 8192;

    MatrixIrProcessor();
    const juce::String getName() const override;
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    // Complete validation and copying precede publication. Failure preserves
    // the authored asset; success invalidates the old prepared core. The input
    // may be originalAsset() itself. This operation is never a live IR swap.
    bool setOriginalAsset(const IrAsset&, std::string& error);
    bool isConfigured() const noexcept { return configured; }
    bool isPrepared() const noexcept { return ready; }
    std::uint32_t preparedSampleRate() const noexcept { return engineRate; }
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
    const IrAsset& originalAsset() const noexcept { return original; }
    const std::string& lastError() const noexcept { return errorText; }
    float wetMixPercent() const noexcept { return mix->get(); }
    float outputTrimDb() const noexcept { return trim->get(); }
    bool setParameterPlain(const juce::String& id, float value);

    // Quiescent control-owner metadata, derived once from the actual converted
    // float LL/LR/RL/RR coefficients: max(1, L1(LL)+L1(LR), L1(RL)+L1(RR)).
    // The 1 covers the aligned dry endpoint of the internal convex MIX. This
    // excludes output trim, host mix/gain, downstream processing and the clock
    // bridge. Finite-FIR sample bound only, not true-peak or sound-quality proof.
    // Unprepared/released/failed preparation has no valid bound and returns NaN.
    double preparedMaximumGainBound() const noexcept
    { return ready ? maximumGainBound : std::numeric_limits<double>::quiet_NaN(); }

    // Complete derived impulse-response support, including the core's 256
    // samples. The SRC delay is already inside the converted coefficients and
    // must not be counted twice here. This is separate from PDC (256 + D).
    std::size_t requiredHistorySamples() const noexcept { return historySamples; }
    // Prepared stored-input dependency, including the full FFT overlap. It is
    // not the analytic response support above, and does not change PDC/tail.
    std::size_t preparedInputHistorySamples() const noexcept
    { return ready ? core.preparedInputHistorySamples() : 0; }

private:
    IrAsset original;
    MatrixConvolver core;
    juce::AudioParameterFloat* mix = nullptr;
    juce::AudioParameterFloat* trim = nullptr;
    // Keep existing float parameter targets; avoid thousands of float-step roundings at high rates.
    juce::SmoothedValue<double> mixSmoothing, trimSmoothing;
    std::array<std::vector<float>, 2> dryHistory;
    std::array<std::array<float, maxFrames>, 2> dryScratch{};
    std::size_t dryPosition = 0;
    std::string errorText;
    std::uint32_t engineRate = 0;
    std::size_t historySamples = 0;
    double maximumGainBound = std::numeric_limits<double>::quiet_NaN();
    bool configured = false, ready = false;
    bool stateAccepted = false, stateSaved = false;
};
} // namespace aura
