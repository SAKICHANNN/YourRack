#pragma once
#include <juce_core/juce_core.h>

namespace aura::session
{
// Recompute declarations derived from the remaining processor slots.
void refreshSlotFeatures(const juce::var& document);
}
