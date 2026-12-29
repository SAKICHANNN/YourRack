#pragma once

#include "Processors.h"
#include "GraphicEqDesign.h"
#include "MatrixConvolver.h"
#include "ScheduledStereoFir.h"
#include <algorithm>
#include <array>
#include <string_view>

namespace aura
{
// Stopped preparation fixes FIR geometry. Optional live edits are designed off
// callback and acknowledged after warm-history same-latency transitions.
class GraphicEqProcessor final : public EffectBase
{
public:
    using PhaseMode = GraphicEqDesign::PhaseMode;
    static constexpr int maxFrames = 8192;
    // High-rate long FIRs use the scheduled tail; supported internal rates include
    // whole-chain oversampling. Endpoint/device qualification remains separate.
    static constexpr std::uint32_t maximumLiveSampleRate = 384000;
    static constexpr std::size_t maxTitleBytes = 4096, maxStateBytes = 128 * 1024;
    explicit GraphicEqProcessor(PhaseMode = PhaseMode::minimumPhase);
    ~GraphicEqProcessor() override;
    const juce::String getName() const override { return "Graphic EQ"; }
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override; // Product panel supplied by the UI owner.

    // All validation/copying precedes publication. Failed edits preserve the
    // original curve. Nonempty source must parse to exactly these doubles.
    bool setCurve(const GraphicEqCurve&, std::string& error,
                  std::string_view sourceText = {}, std::string_view title = {});
    // Stopped/unprepared owner only. Refuses prepared or invalid changes without
    // releasing a working kernel. The next prepare derives the selected phase.
    bool setPhaseMode(PhaseMode, std::string& error);
    PhaseMode phaseMode() const noexcept { return authoredPhase; }
    const GraphicEqCurve& curve() const noexcept { return authored; }
    const std::string& sourceText() const noexcept { return authoredSource; }
    const std::string& title() const noexcept { return authoredTitle; }
    bool isConfigured() const noexcept { return configured; }
    bool isPrepared() const noexcept { return ready; }
    std::uint32_t preparedSampleRate() const noexcept { return engineRate; }
    // Control-owner metadata: uniquely identifies each preparation attempt,
    // including re-preparation with the same rate/tap count and generation.
    std::uint64_t preparedLifetimeId() const noexcept { return preparationEpoch; }
    std::size_t tapCount() const noexcept { return preparedTaps; }
    std::size_t firGroupDelaySamples() const noexcept { return preparedGroupDelay; }
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
    const std::string& lastError() const noexcept { return errorText; }
    float wetMixPercent() const noexcept { return mix->get(); }
    float outputTrimDb() const noexcept { return trim->get(); }
    bool setParameterPlain(const juce::String& id, float value);
    // One message/control owner calls these, never the audio callback. Requests
    // coalesce while one design/transition is outstanding. Phase/rate/taps stay
    // fixed; a quality refusal preserves the audible curve. service publishes
    // authored/source/preview metadata only after audio completion.
    bool requestLiveCurve(const GraphicEqCurve&, std::string& error);
    void serviceLiveEdits();
    bool liveCurveEditPending() const noexcept;
    bool liveCurveEditingAvailable() const noexcept { return ready && bool(live) && engineRate <= maximumLiveSampleRate; }
    std::uint64_t audibleCurveGeneration() const noexcept;
    // Message-owner request identity, in the same prepared lifetime as audible.
    std::uint64_t requestedCurveGeneration() const noexcept;
    const std::string& liveCurveError() const noexcept;
    bool hasLiveCurveEdits() const noexcept { return liveEdited; }
    // Quiescent release outcome; latched across repeated releases until a new
    // preparation/document. A partial fade is not a fully adopted static curve.
    bool unadoptedCurveCancelledOnRelease() const noexcept { return cancelledOnRelease; }
    const std::string& originalLiveSourceText() const noexcept { return liveOriginalSource; }
    void observeCurveChanges(std::atomic<std::uint64_t>* counter) noexcept { curveChanges.store(counter, std::memory_order_release); }
    // Prepared float-kernel diagnostic at FFT bin centres; not a continuous
    // approximation certificate or an assertion of Equalizer APO equivalence.
    double maximumGridErrorDb() const noexcept { return gridErrorDb; }
    double worstGridErrorHz() const noexcept { return gridErrorHz; }
    double maximumGridGainDb() const noexcept { return gridGainDb; }
    double maximumCriticalErrorDb() const noexcept { return criticalErrorDb; }
    double worstCriticalErrorHz() const noexcept { return criticalErrorHz; }
    double maximumErrorDb() const noexcept { return combinedErrorDb; }
    double worstErrorHz() const noexcept { return combinedErrorHz; }
    // Immutable prepared coefficients, not convolution histories. Like curve(),
    // reading requires the owner's existing prepare/release quiescence contract.
    const std::vector<float>& preparedImpulse() const noexcept { return preparedCoefficients; }
    std::size_t requiredHistorySamples() const noexcept { return historySamples; }
    std::size_t preparedInputHistorySamples() const noexcept
    { return ready ? std::max(scheduledRendering ? scheduledCore.preparedInputHistorySamples()
                                               : core.preparedInputHistorySamples(), dryHistory[0].size()) : 0; }

private:
    struct LiveState;
    std::unique_ptr<LiveState> live;
    std::atomic<std::atomic<std::uint64_t>*> curveChanges{nullptr};
    void noteCurveChange() noexcept;
    void beginLiveBlock() noexcept;
    void endLiveBlock() noexcept;
    GraphicEqCurve authored;
    PhaseMode authoredPhase = PhaseMode::minimumPhase;
    std::string authoredSource, authoredTitle, errorText;
    MatrixConvolver core;
    ScheduledStereoFir scheduledCore;
    bool scheduledRendering = false;
    juce::AudioParameterFloat* mix = nullptr;
    juce::AudioParameterFloat* trim = nullptr;
    juce::SmoothedValue<float> mixSmoothing, trimSmoothing;
    std::array<std::vector<float>, 2> dryHistory;
    std::vector<float> preparedCoefficients;
    std::array<std::array<float, maxFrames>, 2> dryScratch{};
    std::size_t dryPosition = 0, preparedTaps = 0, preparedGroupDelay = 0, historySamples = 0;
    std::uint32_t engineRate = 0;
    std::uint64_t preparationEpoch = 0;
    double gridErrorDb = 0, gridErrorHz = 0, gridGainDb = 0;
    double criticalErrorDb = 0, criticalErrorHz = 0, combinedErrorDb = 0, combinedErrorHz = 0;
    bool configured = false, ready = false, stateAccepted = false, stateSaved = false;
    std::size_t fixedDesignMultiplier = 0;
    bool liveEdited = false;
    bool cancelledOnRelease = false;
    std::string liveOriginalSource;
};
}
