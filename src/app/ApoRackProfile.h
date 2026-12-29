#pragma once
#include <juce_core/juce_core.h>

namespace aura
{
enum class ApoProfileLanguage { english, chinese };

// Export a stopped rack to immutable files for the Windows APO package tool.
juce::Result exportApoRackProfile(const juce::File& session, const juce::File& destination);
juce::Result exportApoRackProfile(const juce::File& session, const juce::File& destination, ApoProfileLanguage language);
}
