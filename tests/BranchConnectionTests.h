#pragma once
#include <juce_core/juce_core.h>

namespace aura
{
// Device-independent PCM and session checks; creates no streams or windows.
juce::var runBranchConnectionTests();
}
