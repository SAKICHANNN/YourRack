#pragma once
#include "Processors.h"
#include "ParametricEqKernel.h"
#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace aura
{
class LinearParametricEq;
// Five RBJ bands: low shelf, three bells, high shelf. Shelves use S = 1.
// No output limiter: boost requires headroom chosen with the preamp control.
class ParametricEqProcessor final : public EffectBase
{
  public:
    using BandType = EqBandType;
    using Band = EqBand;
    using Settings = EqSettings;
    using Coefficients = EqCoefficients;
    enum class PhaseMode { minimumPhase, linearPhase };
    explicit ParametricEqProcessor(PhaseMode = PhaseMode::minimumPhase, bool preferShorterFir = false);
    ~ParametricEqProcessor() override;
    PhaseMode phaseMode() const noexcept { return mode; }
    bool prefersShorterFir() const noexcept { return shortFir; }
    const juce::String getName() const override
    { return shortFir ? "Short Linear Parametric EQ" : mode == PhaseMode::linearPhase ? "Linear Parametric EQ" : "Parametric EQ"; }
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    // Owner-side A/B targets; no filter history or audio-thread metadata writes.
    using Tuning = std::array<float, 14>;
    int tuningComparisonSelection();
    bool tuningComparisonDiffers();
    bool selectTuningComparison(int);
    void copyTuningComparison();
    // Transfer targets and the inactive A/B bank to an unprepared unit.
    bool copyTuningFrom(const ParametricEqProcessor&);
    // Portable current-only EQP1 keeps the prepared linear save gate.
    void getCurrentProfileState(juce::MemoryBlock &);
    bool writeProfileTargets(juce::MemoryBlock&) const;
    // Undo applies targets while retaining selection and the inactive tuning.
    bool applyProfileTargets(const void *, int);
    bool setParameterPlain(const juce::String &id, float value);
    Settings settings() const noexcept;
    // Static target transfer, including preamp. It is not a live spectrum or
    // a measurement of a transitioning filter. Invalid arguments return NaN.
    class TargetResponse
    {
    public:
        TargetResponse(const Settings&, double sampleRate) noexcept;
        double atHz(double frequencyHz) const noexcept;
    private:
        std::array<Coefficients, 5> sections{};
        double rate = 0.0, preampDb = 0.0;
    };
    static double responseDb(const Settings &, double sampleRate, double frequencyHz) noexcept;
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    // State capture and lifecycle methods require the existing quiescent owner.
    // Linear mode also accepts a prepared profile restore as an async request.
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
    // Linear mode alone: fixed prepared FIR/PDC, independently serviced live
    // designs. Control/status snapshots may lock; never call them from audio.
    bool linearEditPending() const noexcept;
    bool linearRequestedIsAudible() const noexcept;
    bool linearEditCancelledOnRelease() const noexcept;
    void observeLinearChanges(std::atomic<uint64_t>*) noexcept;
    juce::String linearError() const;
    Settings linearAudibleSettings() const;
    bool restoreLinearAudibleTuning();
    size_t linearTapCount() const noexcept;
    size_t linearGroupDelaySamples() const noexcept;
    size_t preparedInputHistorySamples() const noexcept;
    double linearMaximumErrorDb() const noexcept;
    std::vector<float> linearPreparedImpulse() const;

  private:
    struct History { double z1 = 0, z2 = 0; };
    struct Bank
    {
        Settings values;
        std::array<Coefficients, 5> coefficients{};
        std::array<std::array<History, 5>, 2> history{};
        size_t sectionCount = 0;
        double gain = 1;
    };
    static bool valid(const Settings &) noexcept;
    static Coefficients coefficients(const Band &, double rate) noexcept;
    void initialise(Bank &, const Settings &) noexcept;
    static double tick(Bank &, size_t channel, double input) noexcept;
    void beginTransition(const Settings &, bool sourceJustProcessed = false) noexcept;
    Tuning tuningValues() const noexcept;
    void applyTuningValues(const Tuning &);
    void initialiseTuningComparison();
    std::array<Tuning, 2> tuningBanks{};
    int tuningBank = 0;
    bool tuningBanksInitialised = false;
    std::array<juce::AudioParameterFloat *, 14> controls{};
    const PhaseMode mode;
    const bool shortFir;
    std::unique_ptr<LinearParametricEq> linear;
    std::atomic<uint64_t> linearRestoreRevision{0};
    std::array<Bank, 2> banks{};
    std::atomic<double> publishedRate{0};
    double rate = 0;
    Settings requested;
    int active = 0, fadeLength = 1, fadePosition = 0;
    bool transitioning = false, stateAccepted = true, stateSaved = false;
};
juce::var runParametricEqTests();
} // namespace aura
