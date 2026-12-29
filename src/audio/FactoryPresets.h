#pragma once
#include <juce_core/juce_core.h>
#include <span>

namespace aura
{
struct FactoryPreset
{
    const char* id;
    const char* name;
    const char* description;
};
std::span<const FactoryPreset> factoryPresets();
// Creates an ordinary editable session using the native graph/state producer.
// Never opens a device, prepares DSP, or changes any active graph.
juce::var makeFactoryPreset(const juce::String& id, juce::String& error);
}
