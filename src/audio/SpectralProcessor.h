#pragma once
#include "Processors.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace aura
{
// Original, conservative spectral peak suppressor. This is not an implementation
// or equivalence claim for any proprietary spectral dynamics product.
// Rate-scaled WOLA; storage and FFT tables are prepared before processing.
// No allocation, mutex, I/O or FFT-plan construction in processBlock.
class SpectralProcessor final : public EffectBase
{
  public:
    // Fixed at construction: changing analysis size requires a different graph
    // machine, so running PDC and bypass alignment cannot become stale.
    enum class AnalysisMode { standard, shortWindow, bassLong };
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;
    static bool validSampleRate(double rate) noexcept
    { return std::isfinite(rate) && rate >= minimumSampleRate && rate <= maximumSampleRate; }
    static constexpr int fftSize = 2048, hopSize = 512, bins = fftSize / 2 + 1;
    // Nominal constants above retain their legacy meaning. Invalid preparation
    // rates return zero. Standard keeps the original rate-size schedule; Short
    // halves its FFT and hop sizes; Bass uses four times the Standard sizes.
    // Each mode has different frequency resolution and measured latency.
    static int fftSizeForSampleRate(double, AnalysisMode = AnalysisMode::standard) noexcept;
    explicit SpectralProcessor(AnalysisMode = AnalysisMode::standard);
    AnalysisMode mode() const noexcept { return analysisMode; }
    const juce::String getName() const override
    {
        return analysisMode == AnalysisMode::bassLong ? "Spectral Resonance Bass"
             : analysisMode == AnalysisMode::shortWindow ? "Spectral Resonance Short" : "Spectral Resonance";
    }
    void prepareToPlay(double, int) override;
    void reset() override;
    void releaseResources() override
    {
        ready = false;
        displayRate.store(0, std::memory_order_relaxed);
    }
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override
    {
        return rate > 0 ? activeFftSize / rate : 0;
    }
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    bool stateWasAccepted() const noexcept
    {
        return stateAccepted;
    }
    // Main-thread-only result of the latest getStateInformation call.
    bool stateSaveSucceeded() const noexcept
    {
        return stateSaved;
    }
    bool isPrepared() const noexcept
    {
        return ready;
    }
    int measuredLatencySamples() const noexcept
    {
        return measuredLatency;
    }
    float maximumObservedCutDb() const noexcept
    {
        return observedCut.load(std::memory_order_relaxed);
    }
    static constexpr int displayBands = 64;
    struct ReductionDisplay
    {
        std::array<float, displayBands> cutDb{};
        float sampleRate = 0;
        uint64_t frames = 0;
    };
    // Independent latest atomic band observations, not a synchronized FFT snapshot.
    // Wet-envelope maxima per log band, before Mix/Delta. Never affects DSP/state.
    ReductionDisplay reductionDisplay() const noexcept;
    // Target sensitivity in dB, not an EQ response. Width is the full width at
    // half maximum in octaves; invalid frequency or parameter values return NaN.
    static double focusSensitivityDb(double hz, float center, float width, float gain) noexcept;
    // Main-thread convenience for reproducible tests / integration. Values are plain units.
    bool setParameterPlain(const juce::String &id, float value);
    // Owner/UI-only temporary tuning banks. Mix/Delta and listening recall
    // remain global to this instance; no audio history or state format changes.
    int tuningComparisonSelection();
    bool selectTuningComparison(int);
    bool copyTuningComparison();
    bool tuningComparisonDiffers();
    bool canUndoTuningCopy() const noexcept { return overwrittenTuning.has_value(); }
    bool undoTuningCopy() noexcept;

    // Owner thread only. Group the writes for one edit, never a whole drag.
    // A re-entrant request must leave the outer group intact.
    class ScopedParameterGroup final
    {
      public:
        explicit ScopedParameterGroup(SpectralProcessor&) noexcept;
        ~ScopedParameterGroup();
        ScopedParameterGroup(const ScopedParameterGroup&) = delete;
        explicit operator bool() const noexcept { return entered; }
      private:
        std::atomic<std::uint64_t>& sequence;
        bool entered = false;
    };

  private:
    const AnalysisMode analysisMode;
    struct Settings
    {
        float depth, maxCut, threshold, attack, release, low, high, mix;
        bool delta;
        float frequencyBias, focusHz, focusWidthOct, focusGainDb;
        bool protectEnabled;
        float protectLowHz, protectHighHz;
        float stereoLink;
    };
    Settings settings() const noexcept;
    const Settings& blockSettings() noexcept;
    std::atomic<std::uint64_t> parameterSequence{0};
    Settings audioTargets{}; // Only accessed by preparation and the audio thread.
    struct Tuning
    {
        std::array<float, 14> values{}; // controls in order, excluding Mix.
        bool protect = false;
        bool operator==(const Tuning&) const = default;
    };
    Tuning tuning() const noexcept;
    static bool validTuning(const Tuning&) noexcept;
    void initialiseTuningComparison();
    std::array<Tuning, 2> tuningBanks{};
    std::optional<Tuning> overwrittenTuning;
    bool tuningBanksInitialised = false;
    int tuningBank = 0;
    void clearHistory() noexcept;
    void frame(const Settings &) noexcept;
    std::array<float, 2> sample(float left, float right, const Settings &, float mix, float delta) noexcept;
    std::array<juce::AudioParameterFloat *, 15> controls{};
    juce::AudioParameterBool *deltaControl = nullptr;
    juce::AudioParameterBool *protectControl = nullptr;
    // Active-sized heap storage avoids a maximum-FFT object on the stack and
    // preserves the original low-rate working-set size. Resize only in prepare.
    std::vector<float> window;
    // Ooura packed real FFT; tables are initialized only during preparation.
    std::vector<int> fftPermutation;
    std::vector<double> fftTable;
    std::array<std::vector<float>, 2> input, output;
    std::array<std::vector<double>, 2> spectrum;
    std::vector<float> power, target, envelope;
    std::array<std::vector<float>, 2> channelPower, channelEnvelope;
    // Keep the untouched legacy envelope path until the first reduced-link
    // frame. Returning to 100% releases both histories towards shared targets;
    // it must not discard their different cuts or restart the overlap history.
    bool channelEnvelopesActive = false;
    std::vector<float> frequencyOctaves, frequencyWeights;
    float cachedFrequencyBias = 0;
    float cachedFocusHz = 1000, cachedFocusWidthOct = 1, cachedFocusGainDb = 0;
    int cachedWeightStart = 0, cachedWeightEnd = 0;
    juce::SmoothedValue<float> mixSmoothing, deltaSmoothing;
    int position = 0, hopCount = 0, measuredLatency = 0;
    int activeFftSize = fftSize, activeHopSize = hopSize, activeBins = bins;
    double rate = 0;
    bool ready = false, stateAccepted = true, stateSaved = false;
    std::atomic<float> observedCut{0};
    std::vector<int> displayMap;
    std::array<std::atomic<float>, displayBands> displayCut{};
    std::atomic<float> displayRate{0};
    std::atomic<uint64_t> displayFrames{0};
};
juce::var runSpectralTests();
} // namespace aura
