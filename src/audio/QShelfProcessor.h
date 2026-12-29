#pragma once
#include "Processors.h"
#include "QShelfKernel.h"
#include "LinearParametricEq.h"
#include <atomic>

namespace aura
{
class QShelfProcessor final : public EffectBase
{
public:
    enum class Phase { minimum, linear, shortLinear };
    explicit QShelfProcessor(bool high, Phase = Phase::minimum);
    const juce::String getName() const override;
    QShelfSettings settings() const noexcept;
    bool setParameterPlain(const juce::String&, float);
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    double getTailLengthSeconds() const override;
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool isPrepared() const noexcept { return preparedRate.load(std::memory_order_acquire)>0; }
    double sampleRate() const noexcept { return preparedRate.load(std::memory_order_acquire); }
    bool stateWasAccepted() const noexcept { return accepted; }
    bool stateSaveSucceeded() const noexcept { return saved; }
    bool isLinear() const noexcept { return bool(linear); }
    Phase phaseMode() const noexcept { return phase; }
    bool linearEditPending() const noexcept;
    bool linearRequestedIsAudible() const noexcept;
    bool canRestoreLinearAudibleTuning() const;
    bool restoreLinearAudibleTuning();
    std::size_t preparedInputHistorySamples() const noexcept;
    juce::String linearError() const;
    void observeLinearChanges(std::atomic<std::uint64_t>*) noexcept;
private:
    EqSettings linearSettings() const noexcept;
    const bool highShelf;
    const Phase phase;
    juce::AudioParameterFloat *hz=nullptr,*gain=nullptr,*quality=nullptr;
    QShelfKernel kernel;
    std::unique_ptr<LinearParametricEq> linear;
    std::atomic<double> preparedRate{0};
    std::atomic<std::uint64_t> linearRestoreRevision{0};
    bool accepted=true,saved=false;
};
}
