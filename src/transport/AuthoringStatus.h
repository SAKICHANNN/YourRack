#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <juce_core/juce_core.h>
#include <windows.h>

namespace aura
{
// One authoring message-thread publisher. Owns a fresh immutable file identity
// and a separate cooperative stop event; never constructs audio or plugins.
class AuthoringStatus
{
public:
    AuthoringStatus() = default;
    ~AuthoringStatus();
    AuthoringStatus(const AuthoringStatus&) = delete;
    AuthoringStatus& operator=(const AuthoringStatus&) = delete;
    // Reserves CREATE_NEW and publishes loading before plugin/config work.
    juce::String open(const juce::File& freshStatus);
    // Normal reader contention defers to the next heartbeat without failure.
    // Terminal writes retry for at most 100 ms; false means persistent failure.
    bool publish(const juce::String& phase, int error = 0, const juce::String& reason = {}, bool saved = false);
    bool stopRequested() const;
    void setSurface(const juce::var& value) { surface = value; }
    // One terminal UI hint on the embedded surface, never part of a preset.
    void setAppliedStarter(const juce::String& id)
    {
        if (auto* host = surface.getDynamicObject()) host->setProperty("appliedStarter", id);
    }
    static bool signalStop(const juce::File& status, const juce::File& exe, juce::String& error);
private:
    HANDLE file = INVALID_HANDLE_VALUE, stopEvent = nullptr;
    juce::String stopName;
    uint64_t ownerCreated = 0, revision = 0;
    DWORD statusError = 0;
    bool terminalPublished = false;
    juce::var surface;
};
}
