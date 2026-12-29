#pragma once
#include <juce_core/juce_core.h>
#include <array>
#include <memory>
#include <string>

namespace aura
{
class PluginLibrary;
struct Slot;
struct ListeningProfile
{
    const char* choiceId;
    const char* title;
    const char* purpose;
    const char* filename;
    int referencePhon, listeningPhon;
};
// Authoring commands only. Stored machines use the existing graphic-eq type.
const std::array<ListeningProfile, 2>& listeningProfiles();
const ListeningProfile* findListeningProfile(const juce::String& choice);
std::string listeningProfileSource(const ListeningProfile&);
// No devices, live controls, preparation, network or user file writes.
std::unique_ptr<Slot> makeListeningProfile(PluginLibrary&, const juce::String& choice);
}
