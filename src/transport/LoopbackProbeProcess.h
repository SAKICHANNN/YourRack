#pragma once
#include <juce_core/juce_core.h>
#include <cstdint>
#include <memory>

namespace aura
{
// Desktop/control-thread owner of one explicit same-application diagnostic.
// No method waits positively for a process or opens an audio device. Keep
// polling after a failed bootstrap while active() remains true.
class LoopbackProbeProcess
{
public:
    struct Snapshot
    {
        bool active = false, finished = false, cancelled = false, forced = false;
        bool exitCodeValid = false;
        uint32_t processId = 0, exitCode = 0, winError = 0;
        juce::String error;
    };
    LoopbackProbeProcess();
    ~LoopbackProbeProcess();
    LoopbackProbeProcess(const LoopbackProbeProcess&) = delete;
    LoopbackProbeProcess& operator=(const LoopbackProbeProcess&) = delete;

    // probeArgs begin with --inspect or --measure; the child owns their exact
    // parsing. This owner adds --digital-loopback and its private cancel event.
    // Only the current executable is accepted, never a shell or another helper.
    bool start(const juce::File& sameApp, const juce::StringArray& probeArgs);
    // cancelled records the request even if a racing child subsequently exits
    // zero. A forced/cancelled result must never be presented as qualified.
    void requestStop() noexcept;
    Snapshot poll();
    bool active() const noexcept;
private:
    struct State;
    std::unique_ptr<State> state;
};
}
