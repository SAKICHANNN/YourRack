#pragma once
#include "SharedModeRequest.h"

namespace aura
{
inline juce::File silentPrefillRequestFile(const juce::File& directory, DWORD pid, uint64_t created, uint64_t sequence, bool cancel = false)
{
    return directory.getChildFile("silent-prefill-" + juce::String(pid) + "-" + juce::String(std::to_string(created))
        + "-" + juce::String(std::to_string(sequence)) + (cancel ? "-cancel.json" : ".json"));
}

inline DWORD stageSilentPrefillRequest(const juce::File& target, DWORD pid, uint64_t created, uint64_t sequence,
    uint64_t graph, const juce::String& output, int currentFrames, int desiredFrames)
{
    juce::var root(new juce::DynamicObject());
    auto* request = root.getDynamicObject();
    request->setProperty("ownerPid", juce::int64(pid));
    request->setProperty("ownerCreated", juce::String(std::to_string(created)));
    request->setProperty("sequence", juce::String(std::to_string(sequence)));
    request->setProperty("graphSequence", juce::String(std::to_string(graph)));
    request->setProperty("outputId", output);
    request->setProperty("currentFrames", currentFrames);
    request->setProperty("desiredFrames", desiredFrames); // Zero is an explicit cancellation.
    return stageSharedRouteRequest(target, root);
}

inline bool silentPrefillRequestMatches(const juce::var& root, DWORD pid, uint64_t created, uint64_t sequence,
    uint64_t graph, const juce::String& output, int currentFrames)
{
    uint64_t received = 0, receivedGraph = 0, receivedOwner = 0;
    const auto owner = root["ownerPid"];
    return root.isObject() && root.getDynamicObject()->getProperties().size() == 7
        && (owner.isInt() || owner.isInt64()) && juce::int64(owner) == pid
        && graphSequence(root["ownerCreated"], receivedOwner) && receivedOwner == created
        && graphSequence(root["sequence"], received) && received == sequence
        && graphSequence(root["graphSequence"], receivedGraph) && receivedGraph == graph
        && root["outputId"] == juce::var(output) && root["currentFrames"] == juce::var(currentFrames)
        && root["desiredFrames"].isInt();
}
}
