#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <atomic>

namespace aura
{
// Fixed pinned-JUCE LV2 parameter tree. Attach before opaque state restore:
// notifications confirm port values and explicit host/UI edits; an untouched
// patch cache default is NOT evidence of the restored plugin's actual value.
// Callbacks may run on the DSP thread: no allocation, locks or serialization.
class Lv2HostParameters final : private juce::AudioProcessorParameter::Listener
{
public:
    explicit Lv2HostParameters(juce::AudioProcessor& processor)
    {
        for (auto& flag : known) flag.store(false, std::memory_order_relaxed);
        for (auto* parameter : processor.getParameters()) parameters.add(parameter);
        for (auto* parameter : parameters) parameter->addListener(this);
    }
    ~Lv2HostParameters() override { for (auto* parameter : parameters) parameter->removeListener(this); }
    bool confirmed(int index) const noexcept
    { return index >= 0 && index < int(known.size()) && known[static_cast<size_t>(index)].load(std::memory_order_acquire); }
private:
    void parameterValueChanged(int index, float) override
    { if (index >= 0 && index < int(known.size())) known[static_cast<size_t>(index)].store(true, std::memory_order_release); }
    void parameterGestureChanged(int, bool) override {}
    juce::Array<juce::AudioProcessorParameter*> parameters;
    std::array<std::atomic<bool>, 4096> known;
};
}
