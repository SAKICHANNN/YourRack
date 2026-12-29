#pragma once

#include "Processors.h"
#include "IntuitiveKernel.h"
#include "ColorProcessor.h"
#include <array>
#include <atomic>
#include <optional>
#include <vector>

namespace aura
{
class IntuitiveProcessor final : public EffectBase
{
  public:
    using Settings = IntuitiveKernel::Settings;
    static constexpr int maxFrames = 8192;
    IntuitiveProcessor();
    const juce::String getName() const override { return "Intuitive Voicing"; }
    void prepareToPlay(double sampleRate, int maximumExpectedFrames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    Settings settings() const noexcept;
    bool setParameterPlain(const juce::String &, float);
    double preparedSampleRate() const noexcept { return publishedRate.load(std::memory_order_acquire); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    bool processingFailed() const noexcept { return failed.load(std::memory_order_acquire); }
    bool stateWasAccepted() const noexcept { return stateAccepted; }
    bool stateSaveSucceeded() const noexcept { return stateSaved; }
    // Owner/UI thread only. Full-48 A/B target memories and selected letter
    // survive editor folding and machine/rack save; no audio histories are saved.
    int voicingComparisonSelection();
    // Read both sets of targets on the owner thread without recalling either.
    std::array<Settings, 2> voicingComparisonTargets() const noexcept;
    bool selectVoicingComparison(int);
    // Owner thread. Recall a whole panel without changing the selected bank.
    bool recallVoicing(const Settings&);
    struct VoicingCopyUndo { const IntuitiveProcessor* owner; std::uint64_t revision; Settings previous; };
    std::optional<VoicingCopyUndo> copyVoicingComparison();
    bool canUndoVoicingCopy(const VoicingCopyUndo&) const noexcept;
    bool undoVoicingCopy(const VoicingCopyUndo&) noexcept;

  private:
    void initialiseVoicingComparison();
    std::array<Settings, 2> voicingBanks{};
    std::uint64_t voicingRevision = 0;
    bool voicingBanksInitialised = false;
    int voicingBank = 0;
    bool updateColour(const Settings &) noexcept;
    Settings rawSettings() const noexcept;
    bool readAudioTargets(Settings&) const noexcept;
    std::array<juce::AudioParameterFloat *, IntuitiveKernel::controlCount> controls{};
    ColorProcessor colour{4};
    IntuitiveKernel kernel;
    std::array<float, 4> colourTarget{};
    std::array<std::vector<float>, 2> dryDelay;
    std::array<std::array<float, maxFrames>, 2> neutralScratch{};
    std::size_t dryPosition = 0;
    std::atomic<double> publishedRate{0};
    std::atomic<bool> failed{false};
    std::atomic<std::uint32_t> recallSequence{0};
    double colourInputHighWater = 0;
    bool colourTargetKnown = false, colourWasActive = false;
    std::optional<Settings> appliedRawTargets;
    bool neutralTarget = true;
    int neutralRemaining = 0;
    bool stateAccepted = true, stateSaved = false;
};
} // namespace aura
