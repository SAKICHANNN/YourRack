#pragma once
#include <juce_core/juce_core.h>
#include <cstdint>
#include <memory>

namespace aura
{
// One desktop/control-thread owner. No method waits positively for a process;
// this is not an audio-callback API. The target is an exact render endpoint,
// and the retained route identity must remain alive throughout the source.
class InputTestSignal
{
public:
    enum class Pattern { both, leftThenRight, speaker, speakerRaw };
    enum class Side { quiet, left, right };
    struct Snapshot
    {
        bool active = false, finished = false, cancelled = false, exitCodeValid = false;
        uint32_t processId = 0, exitCode = 0;
        juce::String error;
        Side side = Side::quiet; // Last consumed render segment, not a microphone reading.
    };
    InputTestSignal();
    ~InputTestSignal();
    InputTestSignal(const InputTestSignal&) = delete;
    InputTestSignal& operator=(const InputTestSignal&) = delete;
    // A failed bootstrap may still be active until poll reaps its own child;
    // retain this owner and keep polling even when start returns false.
    bool start(const juce::File& sameApp, const juce::String& exactRenderId,
               uint32_t routePid, uint64_t routeCreated, Pattern pattern = Pattern::both);
    void requestStop() noexcept;
    Snapshot poll();
    bool active() const noexcept;
private:
    struct State;
    std::unique_ptr<State> state;
};

// --input-test-signal endpoint routePid routeCreated stopEventName [--left-then-right | --speaker | --speaker-raw]
// 0: all fixed samples drained; 2: cancelled; every other code is failure.
int runInputTestSignal(const juce::StringArray& fullArgs);

// Pure waveform/argument/PCM checks. Never opens COM, a process or an endpoint.
juce::var inputTestSignalOfflineChecks();
}
