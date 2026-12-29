#pragma once
#include <juce_audio_processors/juce_audio_processors.h>

namespace aura
{
// Actual final-target configuration, shared by discovery and instantiation.
inline bool pluginFormatEnabled(const juce::String& format) noexcept
{
    if (format == "VST3") return JUCE_PLUGINHOST_VST3 != 0;
    if (format == "LV2") return JUCE_PLUGINHOST_LV2 != 0;
    if (format == "CLAP") return AURA_ENABLE_CLAP != 0;
    return false;
}
}
