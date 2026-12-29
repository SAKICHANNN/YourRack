#include "AuthoringStatus.h"
#include "SystemRoute.h"
#include "OwnedExecutableIdentity.h"
#include <objbase.h>
#include <array>
#include <algorithm>
#include <limits>

namespace aura
{
namespace
{
constexpr DWORD statusLimit = 65536;
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
bool integer(const juce::var& value, int64_t minimum, int64_t maximum)
{
    return (value.isInt() || value.isInt64()) && static_cast<juce::int64>(value) >= minimum
        && static_cast<juce::int64>(value) <= maximum;
}
bool phaseValid(const juce::String& phase)
{ return phase == "loading" || phase == "editing" || phase == "saving" || phase == "stopped" || phase == "faulted"; }
struct Handle
{
    HANDLE h = nullptr;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
struct Lock
{
    HANDLE file; OVERLAPPED overlap{}; bool locked = false;
    Lock(HANDLE f, bool exclusive) : file(f)
    { locked = LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, MAXDWORD, MAXDWORD, &overlap) != FALSE; }
    ~Lock() { if (locked) UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap); }
};
bool eventIdentity(const juce::String& name, DWORD pid)
{
    const auto prefix = "Local\\AuraAuthoringStop-" + juce::String(pid) + "-";
    if (!name.startsWith(prefix)) return false;
    const auto suffix = name.substring(prefix.length());
    if (suffix.length() != 38 || suffix[0] != '{' || suffix[37] != '}') return false;
    for (int i = 1; i < 37; ++i)
    {
        const auto c = suffix[i];
        if (i == 9 || i == 14 || i == 19 || i == 24) { if (c != '-') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    GUID id{}; // Syntax first: CLSIDFromString must never resolve a ProgID.
    return SUCCEEDED(CLSIDFromString(suffix.toWideCharPointer(), &id)) && !IsEqualGUID(id, GUID_NULL);
}
}
AuthoringStatus::~AuthoringStatus()
{
    if (stopEvent) CloseHandle(stopEvent);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
}
juce::String AuthoringStatus::open(const juce::File& freshStatus)
{
    if (file != INVALID_HANDLE_VALUE || stopEvent) return "Authoring status is already owned.";
    if (!juce::File::isAbsolutePath(freshStatus.getFullPathName()) || !freshStatus.getParentDirectory().isDirectory())
        return "Invalid authoring status destination.";
    ownerCreated = created(GetCurrentProcess());
    if (!ownerCreated) return "Authoring owner creation identity unavailable.";
    file = CreateFileW(freshStatus.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return "Authoring status CREATE_NEW failed: " + juce::String(GetLastError());
    GUID id{}; std::array<wchar_t, 40> text{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text.data(), int(text.size())))
        return "Authoring stop-event UUID unavailable.";
    stopName = "Local\\AuraAuthoringStop-" + juce::String(GetCurrentProcessId()) + "-" + juce::String(text.data());
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, stopName.toWideCharPointer());
    const DWORD eventError = GetLastError();
    if (!stopEvent || eventError == ERROR_ALREADY_EXISTS)
        return "Fresh authoring stop-event creation failed: " + juce::String(eventError);
    if (!publish("loading")) return "Initial authoring status publication failed: " + juce::String(statusError);
    return {};
}
bool AuthoringStatus::publish(const juce::String& phase, int error, const juce::String& reason, bool saved)
{
    if (file == INVALID_HANDLE_VALUE || !stopEvent || !phaseValid(phase) || terminalPublished || statusError
        || (saved && (phase != "stopped" || error != 0)) || revision == uint64_t(std::numeric_limits<juce::int64>::max()))
        return false;
    const bool terminal = phase == "stopped" || phase == "faulted";
    auto* object = new juce::DynamicObject(); juce::var root(object);
    object->setProperty("schema", "aura-session-authoring-v1");
    object->setProperty("ownerPid", juce::int64(GetCurrentProcessId())); object->setProperty("ownerCreated", juce::String(ownerCreated));
    object->setProperty("revision", juce::int64(++revision)); object->setProperty("phase", phase); object->setProperty("terminal", terminal);
    object->setProperty("error", error); object->setProperty("reason", reason); object->setProperty("stopEvent", stopName);
    object->setProperty("sessionSnapshotSaved", saved);
    if (surface.isObject()) object->setProperty("surface", surface);
    const auto json = juce::JSON::toString(root, true); const auto bytes = json.getNumBytesAsUTF8();
    if (bytes >= statusLimit) { statusError = ERROR_FILE_TOO_LARGE; return false; }
    const auto deadline = GetTickCount64() + 100;
    for (;;)
    {
        Lock lock(file, true);
        if (!lock.locked)
        {
            const DWORD nativeError = GetLastError();
            if (nativeError == ERROR_LOCK_VIOLATION || nativeError == ERROR_IO_PENDING)
            {
                if (!terminal) return true;
                const auto now = GetTickCount64();
                if (now < deadline) { Sleep(static_cast<DWORD>(std::min<uint64_t>(5, deadline - now))); continue; }
                statusError = ERROR_TIMEOUT; return false;
            }
            statusError = nativeError ? nativeError : ERROR_WRITE_FAULT; return false;
        }
        LARGE_INTEGER beginning{}; DWORD written = 0;
        const bool wrote = SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN)
            && WriteFile(file, json.toRawUTF8(), static_cast<DWORD>(bytes), &written, nullptr)
            && written == bytes && SetEndOfFile(file) && (!terminal || FlushFileBuffers(file));
        if (!wrote) { statusError = GetLastError(); if (!statusError) statusError = ERROR_WRITE_FAULT; return false; }
        if (!UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &lock.overlap))
        { statusError = GetLastError(); return false; }
        lock.locked = false; terminalPublished = terminal; return true;
    }
}
bool AuthoringStatus::stopRequested() const
{ return stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0; }
bool AuthoringStatus::signalStop(const juce::File& status, const juce::File& exe, juce::String& error)
{
    // Hold shared lock and deny replacement across read, validation and signal.
    Handle file{CreateFileW(status.getFullPathName().toWideCharPointer(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.h == INVALID_HANDLE_VALUE) { error = "Status file unavailable."; return false; }
    Lock lock(file.h, false);
    if (!lock.locked) { error = "Status file busy; retry."; return false; }
    const auto root = SystemRoute::readStatus(status, error);
    if (error.isNotEmpty()) return false;
    const auto phase = root["phase"].toString();
    if (root["schema"].toString() != "aura-session-authoring-v1" || !integer(root["ownerPid"], 1, MAXDWORD)
        || !root["ownerCreated"].isString() || !integer(root["revision"], 1, INT64_MAX)
        || !root["phase"].isString() || !phaseValid(phase) || phase == "stopped" || phase == "faulted"
        || !root["terminal"].isBool() || bool(root["terminal"]) || !integer(root["error"], INT32_MIN, INT32_MAX)
        || !root["reason"].isString() || !root["stopEvent"].isString()
        || !root["sessionSnapshotSaved"].isBool() || bool(root["sessionSnapshotSaved"]))
    { error = "Invalid or terminal authoring status."; return false; }
    const auto pid = static_cast<DWORD>(static_cast<juce::int64>(root["ownerPid"]));
    const auto event = root["stopEvent"].toString();
    if (!eventIdentity(event, pid)) { error = "Invalid owned authoring stop-event identity."; return false; }
    Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
    std::array<wchar_t, 32768> image{}; DWORD length = static_cast<DWORD>(image.size());
    const auto creation = process.h ? created(process.h) : 0;
    if (!process.h) { error = "Authoring owner process unavailable."; return false; }
    if (WaitForSingleObject(process.h, 0) != WAIT_TIMEOUT)
    { error = "Authoring owner is no longer running."; return false; }
    if (!creation || juce::String(creation) != root["ownerCreated"].toString())
    { error = "Authoring owner creation identity mismatch."; return false; }
    if (!QueryFullProcessImageNameW(process.h, 0, image.data(), &length))
    { error = "Authoring owner executable query failed."; return false; }
    // MSIX AppData virtualization can give the same executable two different
    // Win32 paths. Compare the opened files, never basenames or content hashes.
    // Deny replacement while validating and signalling the retained owner.
    OwnedExecutableIdentity executableIdentity(exe, image.data());
    if (!executableIdentity.matches())
    { error = "Authoring owner executable file identity mismatch or unavailable. " + executableIdentity.diagnostic(); return false; }
    Handle stop{OpenEventW(EVENT_MODIFY_STATE, FALSE, event.toWideCharPointer())};
    if (!stop.h || !SetEvent(stop.h)) { error = "Owned authoring stop event unavailable."; return false; }
    return true;
}
}
