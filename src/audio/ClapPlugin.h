#pragma once
#include <atomic>
#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>

namespace aura
{
// Lifecycle/state/editor calls belong to the JUCE message thread. The owner must
// stop and join audio callbacks before releaseResources(), state load or destruction.
class ClapPlugin final : public juce::AudioPluginInstance, private juce::Timer
{
  public:
    // nativeIds, when supplied, is replaced with the full IDs aligned with the descriptions.
    static juce::Array<juce::PluginDescription> scan(const juce::File &, juce::String *error = nullptr,
                                                   juce::StringArray *nativeIds = nullptr);
    static std::unique_ptr<ClapPlugin> create(const juce::PluginDescription &, juce::String &error,
                                             const juce::String &nativeId = {});
    ~ClapPlugin() override;
    const juce::String getName() const override;
    juce::String getNativeId() const;
    void fillInPluginDescription(juce::PluginDescription &) const override;
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override;
    bool isBusesLayoutSupported(const BusesLayout &) const override;
    bool canAddBus(bool isInput) const override;
    bool acceptsMidi() const override
    {
        return false;
    }
    bool producesMidi() const override
    {
        return false;
    }
    double getTailLengthSeconds() const override
    {
        return 0.0;
    }
    bool hasEditor() const override;
    juce::AudioProcessorEditor *createEditor() override;
    int getNumPrograms() override
    {
        return 1;
    }
    int getCurrentProgram() override
    {
        return 0;
    }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override
    {
        return {};
    }
    void changeProgramName(int, const juce::String &) override {}
    void getStateInformation(juce::MemoryBlock &) override;
    void setStateInformation(const void *, int) override;
    bool consumeRestartRequest() noexcept;
    bool restartPending() const noexcept;
    bool activationFailed() const noexcept;
    juce::String getStateSaveError() const; // Main-thread operation-local diagnostic.
    juce::String getLastError() const;
    // Non-owning graph observer. Attach/detach on the message thread only while
    // audio is stopped; the graph counter must outlive the attachment.
    void observeParameterChanges(std::atomic<uint64_t>* counter) noexcept;

  private:
    struct Impl;
    struct Parameter;
    struct Editor;
    ClapPlugin();
    bool canApplyBusCountChange(bool isInput, bool isAdding, BusProperties&) override;
    void timerCallback() override;
    void notePluginParameterChange() noexcept;
    std::atomic<uint64_t>* parameterChanges = nullptr;
    std::unique_ptr<Impl> impl;
};
} // namespace aura
