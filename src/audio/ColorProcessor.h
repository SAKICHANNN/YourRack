#pragma once
#include "Processors.h"
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

namespace aura
{
// Original residual colour topology, not a model of a named analogue device.
// Quality is part of the fixed builtin identity; it cannot change during rendering.
class ColorProcessor final : public EffectBase, private juce::AudioProcessorParameter::Listener
{
  public:
    static constexpr int maxFrames = 8192;
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;
    static bool validSampleRate(double rate) noexcept
    { return std::isfinite(rate) && rate >= minimumSampleRate && rate <= maximumSampleRate; }
    explicit ColorProcessor(int factor = 4);
    ~ColorProcessor() override;
    enum class MatchState { inactive, idle, requested, measuring, completed };
    enum class MatchIssue { none, changed, nonfinite, silence, correctionRange, trimRange, headroom };
    struct LevelMatch
    {
        MatchIssue issue = MatchIssue::none;
        double dryRms = 0, wetRms = 0, peak = 0, correctionDb = 0;
        float targetTrimDb = 0;
        std::array<float, 4> parameters{};
        uint64_t generation = 0;
    };
    // Request/read/apply are confined to the same UI (or stopped offline owner) thread.
    // Audio publishes an immutable result until that thread requests another capture.
    bool requestLevelMatch() noexcept;
    MatchState levelMatchState() const noexcept { return matchState.load(std::memory_order_acquire); }
    bool readLevelMatch(LevelMatch&) const noexcept;
    bool levelMatchIsCurrent(const LevelMatch&) const noexcept;
    bool applyLevelMatch();
    // Owner/UI-only temporary tone banks. Folding an editor preserves them;
    // session state continues to contain only the actual four parameter targets.
    int toneComparisonSelection();
    bool selectToneComparison(int, std::optional<float> previousWetMix = {});
    // A temporary dry audition may supply the saved Mix without writing it.
    bool toneComparisonDiffers(std::optional<float> wetMix = {});
    void copyToneComparison(std::optional<float> wetMix = {});
    bool canUndoToneCopy() const noexcept { return overwrittenTone.has_value(); }
    bool undoToneCopy() noexcept;
    // Stopped rack replacement only. Never transfer FIR or measurement history.
    bool copyTuningFrom(const ColorProcessor& source);
    const juce::String getName() const override;
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    // Processing-owner reset: clear preallocated histories and snap live
    // targets without changing parameters, tone banks or prepared latency.
    void reset() noexcept override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    bool isPrepared() const noexcept { return ready; }
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    // Result of the latest main-thread capture, like SpectralProcessor.
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
    bool setParameterPlain(const juce::String &id, float value);
    int oversamplingFactor() const noexcept { return factor; }
    int paddingSamples() const noexcept { return padding; }
    double rawLatencySamples() const noexcept { return rawLatency; }
    int measuredLatencySamples() const noexcept { return latency; }

  private:
    void parameterValueChanged(int, float) override { parameterGeneration.fetch_add(1, std::memory_order_relaxed); }
    void parameterGestureChanged(int, bool) override {}
    void finishLevelMatch(MatchIssue) noexcept;
    void measureFrame(double dryEnergy, double wetEnergy, double peak) noexcept;
    std::atomic<MatchState> matchState{MatchState::inactive};
    std::atomic<uint64_t> parameterGeneration{0};
    LevelMatch matchResult;
    int64_t settleFrames = 0, captureFrames = 0, measuredFrames = 0;
    double measuredDry = 0, measuredWet = 0, measuredPeak = 0;
    bool capturing = false;
    using Oversampler = juce::dsp::Oversampling<double>;
    std::array<float, 4> settings() const noexcept;
    bool readTone(std::array<float, 4>&) const noexcept;
    std::atomic<uint64_t> toneSequence{0};
    std::array<float, 4> audioTargets{}; // Processing owner only.
    void initialiseToneComparison();
    std::array<std::array<float, 4>, 2> toneBanks{};
    std::optional<std::array<float, 4>> overwrittenTone;
    bool toneBanksInitialised = false;
    int toneBank = 0;
    static double residue(double input, double gain, double biasTanh) noexcept;
    void processChunk(juce::AudioBuffer<float> &, int start, int count) noexcept;
    const int factor;
    std::array<juce::AudioParameterFloat *, 4> controls{};
    std::unique_ptr<Oversampler> oversampler;
    juce::AudioBuffer<double> scratch;
    std::array<std::vector<float>, 2> dryHistory;
    std::array<std::array<double, 8>, 2> paddingHistory{};
    std::array<double, 2> previousResidue{}, previousDcOutput{};
    juce::SmoothedValue<double> driveSmoothing, biasSmoothing, mixSmoothing, trimSmoothing;
    size_t dryPosition = 0, paddingPosition = 0;
    int latency = 0, padding = 0;
    double rate = 0, rawLatency = 0, dcPole = 0;
    double lastDrive = 0, lastBias = 0, lastTrim = 0;
    double curveGain = 1, biasTanh = 0, trimGain = 1;
    bool ready = false, stateAccepted = true, stateSaved = false;
};
juce::var runColorTests();
} // namespace aura
