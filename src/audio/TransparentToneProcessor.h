#pragma once
#include "Processors.h"
#include "TransparentToneKernel.h"
#include <array>
#include <atomic>
#include <cstdint>

namespace aura
{
class TransparentToneProcessor final : public EffectBase
{
public:
    using Settings = TransparentToneKernel::Settings;
    static constexpr int maxFrames = 8192, stateSize = 28;
    TransparentToneProcessor();
    const juce::String getName() const override { return "Transparent Tone"; }
    juce::AudioProcessorEditor* createEditor() override;
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    // Recursive IIR history has no finite support. This conventional tail value
    // does not make history finite or permit switching without preroll.
    double getTailLengthSeconds() const override { return 2.; }
    Settings settings() const noexcept;
    bool setParameterPlain(const juce::String&, float);
    // One message-thread edit, with a separate host gesture per changed fader.
    bool recallCurve(const Settings& values) { return publishCurve(values, true); }
    std::uint32_t curveRevision() const noexcept { return publication.load(); }
    bool isPrepared() const noexcept { return preparedSampleRate() > 0; }
    double preparedSampleRate() const noexcept { return rate.load(std::memory_order_acquire); }
    bool processingFailed() const noexcept { return failed.load(std::memory_order_acquire); }
    bool stateWasAccepted() const noexcept { return accepted; }
    bool stateSaveSucceeded() const noexcept { return saved; }
    // UI shows the target design at the current rate (48k preview when stopped).
    // These helpers inspect parameter targets, never the audio owner's histories.
    double previewSampleRate() const noexcept;
    double targetHeadroomDb() const noexcept;
    double targetResponseDb(double frequencyHz) const noexcept;

private:
    bool publishCurve(const Settings&, bool gestures);
    bool updateCurve() noexcept;
    std::atomic<std::uint32_t> publication{0};
    std::array<juce::AudioParameterFloat*, 6> controls{};
    TransparentToneKernel kernel;
    std::atomic<double> rate{0};
    std::atomic<bool> failed{false};
    bool accepted = true, saved = false;
};
}
