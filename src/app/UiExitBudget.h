#pragma once
#include <juce_core/juce_core.h>
namespace aura
{
// Windows ordinary-control only. Caller must confirm all owners/defaults/files
// are released. The process-lifetime worker uses only Win32 after it is armed.
bool armUiExitBudget(const juce::File& directory);
}
