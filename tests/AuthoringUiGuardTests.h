#pragma once
#include <juce_core/juce_core.h>

namespace aura
{
// No devices/plugins/visible windows. The fixture hook only recognizes a copy
// whose basename starts AuraAuthoringUiGuardFixture-; ordinary app is untouched.
bool tryRunAuthoringUiGuardFixture(const juce::StringArray& arguments, int& exitCode);
juce::var runAuthoringUiGuardTests(const juce::File& executable, const juce::File& evidenceDirectory);
}
