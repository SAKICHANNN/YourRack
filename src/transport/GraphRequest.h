#pragma once
#include "LiveSessionReceipt.h"
#include "SharedTransport.h"
#include <limits>

namespace aura
{
inline constexpr const char* graphHandoffCapability = "aura-warmup-v5";
// All frame terms are bounded before multiplication. The deadline is anchored
// to launch, never to the latest packet or poll, and is frozen after ready ack.
inline bool graphWarmupDeadline(uint64_t launched, uint32_t rate, uint32_t quanta, uint64_t coverage,
    uint32_t oldLatency, uint32_t newLatency, uint64_t& deadline) noexcept
{
    if (!transport::supportedSampleRate(rate) || quanta < 1 || quanta >= transport::capacity / 2
        || coverage < newLatency || coverage > transport::maximumWarmupCoverage
        || oldLatency > transport::maximumPreparedLatency || newLatency > transport::maximumPreparedLatency) return false;
    const uint64_t k = coverage / transport::frames + (coverage % transport::frames != 0) + 1;
    const uint64_t fade = ((uint64_t(rate) + 99) / 100 + transport::frames - 1) / transport::frames * transport::frames;
    // The renderer starts the fade inside a quantum, but the terminal receipt
    // still waits for that whole callback. Budget the last partial quantum here.
    const uint64_t silence = newLatency > oldLatency
        ? (uint64_t(newLatency) - oldLatency + transport::frames - 1) / transport::frames * transport::frames : 0;
    const uint64_t processingFrames = (quanta + k) * transport::frames + 2 * fade + silence;
    const uint64_t duration = 12000 + (1000 * processingFrames + rate - 1) / rate;
    if (launched > UINT64_MAX - duration) return false;
    deadline = launched + duration; return true;
}
inline bool graphSequence(const juce::var& value, uint64_t& result)
{
    if (!value.isString()) return false;
    const auto s = value.toString();
    if (s.isEmpty() || s.length() > 20 || (s.length() > 1 && s[0] == '0')) return false;
    uint64_t number = 0;
    for (auto c : s)
    {
        if (c < '0' || c > '9' || number > (UINT64_MAX - uint64_t(c - '0')) / 10) return false;
        number = number * 10 + uint64_t(c - '0');
    }
    result = number; return true;
}
inline juce::File graphRequestFile(const juce::File& directory, uint64_t sequence)
{ return directory.getChildFile("graph-request-" + juce::String(std::to_string(sequence)) + ".aura"); }
inline bool graphSessionShape(const juce::var& root)
{
    return session::shape(root);
}
// Control-thread only. Sharing=READ excludes writers and refuses a producer's
// still-open exclusive CREATE_NEW handle. Thus partial publication is retried.
inline DWORD readGraphFile(const juce::File& path, juce::var& root)
{
    HANDLE h = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{h};
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(h, &length)) return GetLastError();
    if (length.QuadPart <= 0 || length.QuadPart > 32 * 1024 * 1024) return ERROR_INVALID_DATA;
    juce::MemoryBlock bytes(static_cast<size_t>(length.QuadPart)); DWORD count = 0;
    if (!ReadFile(h, bytes.getData(), static_cast<DWORD>(bytes.getSize()), &count, nullptr)) return GetLastError();
    if (count != bytes.getSize() || !detail::completeLiveReceiptJson(static_cast<const char*>(bytes.getData()), bytes.getSize()))
        return ERROR_INVALID_DATA;
    if (juce::JSON::parse(juce::String::fromUTF8(static_cast<const char*>(bytes.getData()), static_cast<int>(count)), root).failed()
        || !graphSessionShape(root)) return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}
inline bool graphRequestIdentity(const juce::var& root, uint64_t sequence, DWORD pid, uint64_t created)
{
    const auto meta = root["graphRequest"], owner = meta["ownerPid"];
    return meta.isObject() && meta["sequence"].isString() && meta["sequence"].toString() == juce::String(std::to_string(sequence))
        && meta["handoffCapability"].isString() && meta["handoffCapability"].toString() == graphHandoffCapability
        && (owner.isInt() || owner.isInt64()) && static_cast<juce::int64>(owner) == static_cast<juce::int64>(pid)
        && meta["ownerCreated"].isString() && meta["ownerCreated"].toString() == juce::String(std::to_string(created));
}
struct NativeGraphStage
{
    static DWORD write(HANDLE h, const char* bytes, DWORD size)
    {
        DWORD count = 0;
        if (!WriteFile(h, bytes, size, &count, nullptr)) return GetLastError();
        return count == size ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
    }
    static DWORD flush(HANDLE h) { return FlushFileBuffers(h) ? 0 : GetLastError(); }
    static DWORD close(HANDLE h) { return CloseHandle(h) ? 0 : GetLastError(); }
    static DWORD publish(const juce::File& from, const juce::File& to)
    { return MoveFileW(from.getFullPathName().toWideCharPointer(), to.getFullPathName().toWideCharPointer()) ? 0 : GetLastError(); }
};
inline juce::File pendingRouteFile(const juce::File& target)
{ return target.getSiblingFile(target.getFileName() + "-" + juce::Uuid().toString() + ".pending"); }

// Keep the exclusive handle until the owner is ready to publish. In particular,
// a delayed UI tick must never expose a closed, replaceable staging file.
template<class Stage = NativeGraphStage>
inline DWORD writePendingRouteFile(const juce::File& pending, const juce::String& bytes, HANDLE& handle,
                                    bool removableOnCancel = false)
{
    const auto size = bytes.getNumBytesAsUTF8();
    if (!size) return ERROR_INVALID_DATA;
    if (size > (std::numeric_limits<DWORD>::max)()) return ERROR_FILE_TOO_LARGE;
    const DWORD access = GENERIC_WRITE | (removableOnCancel ? DELETE : 0);
    handle = CreateFileW(pending.getFullPathName().toWideCharPointer(), access, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    const auto error = Stage::write(handle, bytes.toRawUTF8(), static_cast<DWORD>(size));
    return error ? error : Stage::flush(handle);
}

template<class Stage = NativeGraphStage>
inline DWORD finishPendingRouteFile(HANDLE& handle, DWORD error, const juce::File& pending, const juce::File& target)
{
    if (handle == INVALID_HANDLE_VALUE) return error ? error : ERROR_INVALID_HANDLE;
    const auto closed = Stage::close(handle);
    handle = INVALID_HANDLE_VALUE;
    if (error || closed) return error ? error : closed;
    return Stage::publish(pending, target);
}

template<class Stage = NativeGraphStage>
inline DWORD stageNewRouteFile(const juce::File& target, const juce::String& bytes)
{
    const auto pending = pendingRouteFile(target);
    HANDLE handle = INVALID_HANDLE_VALUE;
    const auto error = writePendingRouteFile<Stage>(pending, bytes, handle);
    return finishPendingRouteFile<Stage>(handle, error, pending, target);
}

// root belongs to the caller's private copy. Neither the edit in the rack
// nor a saved source session may acquire the transient handoff metadata.
inline DWORD encodeGraphRequest(juce::var& root, uint64_t sequence, DWORD pid, uint64_t created,
                                bool prepareFirstEditor, juce::String& bytes)
{
    if (!sequence || !pid || !created) return ERROR_INVALID_PARAMETER;
    if (!graphSessionShape(root)) return ERROR_INVALID_DATA;
    auto* meta = new juce::DynamicObject();
    meta->setProperty("sequence", juce::String(std::to_string(sequence)));
    meta->setProperty("ownerPid", static_cast<juce::int64>(pid));
    meta->setProperty("ownerCreated", juce::String(std::to_string(created)));
    meta->setProperty("handoffCapability", graphHandoffCapability);
    // This one-shot display hint belongs to the handoff, never to the saved sound.
    if (prepareFirstEditor) meta->setProperty("prepareFirstEditor", true);
    root.getDynamicObject()->setProperty("graphRequest", juce::var(meta));
    bytes = juce::JSON::toString(root);
    return bytes.getNumBytesAsUTF8() > 32 * 1024 * 1024 ? ERROR_FILE_TOO_LARGE : ERROR_SUCCESS;
}

template<class Stage = NativeGraphStage>
inline DWORD stageGraphRequest(const juce::File& source, const juce::File& directory, uint64_t sequence, DWORD pid, uint64_t created,
                               bool prepareFirstEditor = false)
{
    if (!sequence || !pid || !created) return ERROR_INVALID_PARAMETER;
    juce::var root; const auto error = readGraphFile(source, root); if (error) return error;
    juce::String bytes;
    if (const auto encoded = encodeGraphRequest(root, sequence, pid, created, prepareFirstEditor, bytes)) return encoded;
    return stageNewRouteFile<Stage>(graphRequestFile(directory, sequence), bytes);
}
}
