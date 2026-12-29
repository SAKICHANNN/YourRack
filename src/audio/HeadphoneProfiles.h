#pragma once

#include "GraphicEqDesign.h"
#include <juce_core/juce_core.h>
#include <memory>
#include <vector>

namespace aura
{
class PluginLibrary;
struct Slot;

// A small pinned, offline selection from AutoEq's recommended results. Exact
// model/earpad/impedance names and measurement credit are part of the identity.
struct HeadphoneProfile
{
    juce::String id, model, measurementSource, target, sourceUrl, sourceText;
};

const std::vector<HeadphoneProfile>& headphoneProfiles();
const HeadphoneProfile* findHeadphoneProfile(const juce::String& id);
juce::String headphoneProfileChoiceId(const HeadphoneProfile&, GraphicEqDesign::PhaseMode);
// Failure clears the profile and returns the default phase. Choice IDs are authoring commands only;
// saved machines retain the ordinary graphic-eq built-in identity and state.
bool parseHeadphoneProfileChoice(const juce::String& choice,
                                const HeadphoneProfile*& profile, GraphicEqDesign::PhaseMode& phase);
// Stopped authoring only: configures a new, unprepared Curve EQ. Does not open
// devices, prepare/process audio, change output settings, or write user files.
std::unique_ptr<Slot> makeHeadphoneProfile(PluginLibrary&, const HeadphoneProfile&,
                                         GraphicEqDesign::PhaseMode, juce::String& error);
}
