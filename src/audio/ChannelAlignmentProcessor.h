#pragma once
#include "Processors.h"
#include "AudioPeakEnvelope.h"
#include "ChannelAlignmentKernel.h"
#include "FractionalAlignmentKernel.h"
#include <atomic>

namespace aura
{
class ChannelAlignmentProcessor final : public EffectBase
{
  public:
    using Settings = ChannelAlignmentSettings;
    explicit ChannelAlignmentProcessor(bool precision = false);
    const juce::String getName() const override { return precise ? "Precision Alignment" : "Channel Alignment"; }
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override
    { return .02 + (precise ? 128. / (isPrepared() ? preparedSampleRate() : 44100.) : 0.); }
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    bool setParameterPlain(const juce::String &id, float value);
    Settings settings() const noexcept;
    static int targetDelaySamples(float ms, double rate) noexcept { return ChannelAlignmentKernel::delaySamples(ms, rate); }
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    bool isPrecisionAlignment() const noexcept { return precise; }
    std::size_t preparedInputHistorySamples() const noexcept
    { return !isPrepared() ? 0 : precise ? fractional.requiredHistorySamples() : std::size_t(std::ceil(preparedSampleRate() * .02)); }
    // Recent per-channel processor-output sample peaks, before host node trim.
    // -1 means unprepared, invalid, empty or older than350ms; not RMS/true peak.
    float outputSamplePeak(std::size_t channel) const noexcept;
    float outputDisplayPeak(std::size_t channel) const noexcept;
    // Lifecycle and state capture/restore are stopped-owner operations.
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }

  private:
    void publishOutputPeaks(const juce::AudioBuffer<float>&) noexcept;
    void clearOutputPeaks() noexcept { peakCompletedAt.store(0,std::memory_order_release); for (auto& peak : displayPeaks) peak.reset(); }
    std::array<std::atomic<float>,2> outputPeaks{};
    std::array<AudioPeakEnvelope,2> displayPeaks;
    std::atomic<juce::int64> peakCompletedAt{0};
    const bool precise;
    std::array<juce::AudioParameterFloat *, 4> controls{};
    std::array<juce::AudioParameterBool *, 2> inversions{};
    ChannelAlignmentKernel kernel;
    FractionalAlignmentKernel fractional;
    std::atomic<double> publishedRate{0};
    bool stateAccepted = true, stateSaved = false;
};
juce::var runChannelAlignmentTests();
} // namespace aura
