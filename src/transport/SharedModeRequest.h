#pragma once
#include "GraphRequest.h"

namespace aura
{
inline constexpr DWORD sharedModeRequestLimit = 8192;

inline juce::File sharedModeRequestFile(const juce::File& directory, DWORD pid, uint64_t created, uint64_t sequence)
{
    return directory.getChildFile("shared-mode-request-" + juce::String(pid) + "-"
        + juce::String(std::to_string(created)) + "-" + juce::String(std::to_string(sequence)) + ".json");
}

inline DWORD stageSharedRouteRequest(const juce::File& target, const juce::var& root)
{
    const auto bytes = juce::JSON::toString(root);
    if (bytes.getNumBytesAsUTF8() > sharedModeRequestLimit) return ERROR_FILE_TOO_LARGE;
    return stageNewRouteFile(target, bytes);
}

inline DWORD stageSharedModeRequest(const juce::File& target, DWORD pid, uint64_t created, uint64_t sequence,
    uint64_t graph, const juce::String& output, bool fromRaw, bool raw)
{
    auto* request = new juce::DynamicObject();
    juce::var root(request);
    request->setProperty("ownerPid", juce::int64(pid));
    request->setProperty("ownerCreated", juce::String(std::to_string(created)));
    request->setProperty("sequence", juce::String(std::to_string(sequence)));
    request->setProperty("graphSequence", juce::String(std::to_string(graph)));
    request->setProperty("outputId", output);
    request->setProperty("fromRaw", fromRaw);
    request->setProperty("raw", raw);
    return stageSharedRouteRequest(target, root);
}
inline DWORD readSharedModeRequest(const juce::File& file, juce::var& root)
{
    HANDLE handle = CreateFileW(file.getFullPathName().toWideCharPointer(), GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{handle};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size)) return GetLastError();
    if (size.QuadPart <= 0 || size.QuadPart > sharedModeRequestLimit) return ERROR_INVALID_DATA;
    char bytes[sharedModeRequestLimit];
    const auto expected = static_cast<DWORD>(size.QuadPart);
    DWORD read = 0;
    if (!ReadFile(handle, bytes, expected, &read, nullptr)) return GetLastError();
    if (read != expected || !detail::completeLiveReceiptJson(bytes, read)
        || juce::JSON::parse(juce::String::fromUTF8(bytes, static_cast<int>(read)), root).failed()) return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}

inline bool sharedModeRequestMatches(const juce::var& root, DWORD pid, uint64_t created, uint64_t sequence,
    uint64_t graph, const juce::String& output, bool fromRaw)
{
    const auto owner = root["ownerPid"];
    uint64_t received = 0, receivedGraph = 0, receivedOwnerCreated = 0;
    return root.isObject() && root.getDynamicObject()->getProperties().size() == 7
        && (owner.isInt() || owner.isInt64()) && static_cast<juce::int64>(owner) == pid
        && graphSequence(root["ownerCreated"], receivedOwnerCreated) && receivedOwnerCreated == created
        && graphSequence(root["sequence"], received) && received == sequence
        && graphSequence(root["graphSequence"], receivedGraph) && receivedGraph == graph
        && root["outputId"].isString() && root["outputId"].toString() == output
        && root["fromRaw"].isBool() && bool(root["fromRaw"]) == fromRaw
        && root["raw"].isBool() && bool(root["raw"]) != fromRaw;
}
}
