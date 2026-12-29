#pragma once
#include <juce_events/juce_events.h>
#include "transport/WorkerControlClient.h"

namespace aura
{
// Bounded real-route qualification. No audio samples are retained here.
class SystemPlaybackProbe final : private juce::Timer
{
public:
    ~SystemPlaybackProbe() override;
    void start(const juce::String& configuration, const juce::String& freshReport, const juce::File& executable);
    void requestStop();
    std::function<void(int)> onComplete;
private:
    void timerCallback() override;
    void fail(const juce::String& reason);
    void checkpoint(const char* event);
    bool publish();
    void finish();
    RouteProcess route;
    WorkerControlClient controls;
    juce::File configurationFile, reportFile, routeDirectory, statusFile;
    HANDLE reportHandle = INVALID_HANDLE_VALUE;
    juce::var configuration;
    juce::Array<juce::var> checkpoints, receipts;
    juce::String failure;
    uint64_t started = 0, baseline = 0, sampledAt = 0, commandAt = 0, beforeRevision = 0;
    int nextCommand = 0;
    bool stopping = false, done = false, reportWriteFailed = false, awaiting = false;
};
}
