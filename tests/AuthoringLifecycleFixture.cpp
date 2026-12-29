#include "transport/AuthoringStatus.h"
#include <objbase.h>

namespace
{
struct Handle { HANDLE h = nullptr; ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{}; if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
juce::String eventName()
{
    GUID id{}; wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, 40)) return {};
    return "Local\\AuraAuthoringStop-" + juce::String(GetCurrentProcessId()) + "-" + juce::String(text);
}
bool write(HANDLE file, const juce::String& json)
{
    OVERLAPPED overlap{}; const auto deadline = GetTickCount64() + 100;
    while (!LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap))
    {
        const DWORD error = GetLastError();
        if ((error != ERROR_LOCK_VIOLATION && error != ERROR_IO_PENDING) || GetTickCount64() >= deadline) return false;
        Sleep(1);
    }
    LARGE_INTEGER beginning{}; DWORD written = 0; const auto bytes = static_cast<DWORD>(json.getNumBytesAsUTF8());
    const bool ok = SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN) && WriteFile(file, json.toRawUTF8(), bytes, &written, nullptr)
        && written == bytes && SetEndOfFile(file);
    const bool unlocked = UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap) != FALSE; return ok && unlocked;
}
}
// Faults selected solely by this test executable's fixed basename. Production
// --session-authoring has no fixture flags and never receives arbitrary args.
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--nested-child") { Sleep(INFINITE); return 0; }
    if (argc != 4 || std::wstring(argv[1]) != L"--session-authoring") return 2;
    wchar_t executable[32768]{}; const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
    if (!length || length >= 32768) return 3;
    const auto mode = juce::File(juce::String(executable)).getFileNameWithoutExtension().fromLastOccurrenceOf("-", false, false);
    juce::var config;
    if (juce::JSON::parse(juce::File(argv[2]).loadFileAsString(), config).failed() || !config.isObject()) return 4;
    if (mode == "startuphang") { Sleep(INFINITE); return 0; }
    auto openEvent = [&](const char* key, DWORD access) -> HANDLE
    { const auto name = config[key].toString(); return name.isEmpty() ? nullptr : OpenEventW(access, FALSE, name.toWideCharPointer()); };
    Handle gate{openEvent("gate", SYNCHRONIZE)}, busyAck{openEvent("busyAck", EVENT_MODIFY_STATE)}, release{openEvent("release", SYNCHRONIZE)};
    // Proper lifecycle modes use the actual production publisher.
    if (mode == "stop" || mode == "hang" || mode == "hangterminal" || mode == "terminalexit23" || mode == "crash259")
    {
        aura::AuthoringStatus status;
        if (status.open(juce::File(argv[3])).isNotEmpty() || !status.publish("editing")) return 5;
        if (mode == "hangterminal" || mode == "terminalexit23")
        {
            if (!status.publish("stopped")) return 6;
            if (mode == "hangterminal") { Sleep(INFINITE); return 0; }
            if (!gate.h) return 7;
            while (WaitForSingleObject(gate.h, 0) != WAIT_OBJECT_0) Sleep(1);
            ExitProcess(23);
        }
        const auto started = GetTickCount64(); auto published = started;
        for (;;)
        {
            const auto now = GetTickCount64();
            if (mode == "crash259" && now - started >= 150) ExitProcess(259);
            if (mode != "hang" && status.stopRequested()) return status.publish("stopped", 0, {}, false) ? 0 : 8;
            if (now - published >= 50) { if (!status.publish("editing")) return 9; published = now; }
            Sleep(1);
        }
    }
    // Raw producer exists only here to violate otherwise immutable contracts.
    Handle file{CreateFileW(argv[3], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.h == INVALID_HANDLE_VALUE) return 10;
    if (mode == "malformed") { if (!write(file.h, "{")) return 11; Sleep(INFINITE); return 0; }
    const auto stopName = eventName(); if (stopName.isEmpty()) return 12;
    Handle stop;
    if (mode != "delayedstop") stop.h = CreateEventW(nullptr, TRUE, FALSE, stopName.toWideCharPointer());
    if (mode != "delayedstop" && !stop.h) return 13;
    Handle nested; DWORD descendantPid = 0; bool nestedMember = false;
    if (mode == "nestedstop" || mode == "nestedhang" || mode == "descendant")
    {
        nested.h = CreateJobObjectW(nullptr, nullptr); if (!nested.h) return 14;
        if (mode == "nestedstop")
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{}; limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(nested.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return 15;
        }
        std::wstring command = L"\"" + std::wstring(executable) + L"\" --nested-child";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        if (!CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
            nullptr, nullptr, &startup, &child)) return 16;
        Handle process{child.hProcess}, thread{child.hThread}; descendantPid = child.dwProcessId; BOOL belongs = FALSE;
        if (!AssignProcessToJobObject(nested.h, process.h) || !IsProcessInJob(process.h, nested.h, &belongs)
            || !belongs || ResumeThread(thread.h) == static_cast<DWORD>(-1)) return 17;
        nestedMember = true;
    }
    uint64_t revision = mode == "stale" ? 2 : 1;
    auto status = [&](const char* phase, bool terminal)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty("schema", mode == "wrongschema" ? "aura-system-route-v1" : "aura-session-authoring-v1");
        o->setProperty("ownerPid", mode == "foreign" ? config["foreignPid"] : juce::var(juce::int64(GetCurrentProcessId())));
        o->setProperty("ownerCreated", mode == "foreign" ? config["foreignCreated"]
            : juce::var(juce::String(created(GetCurrentProcess()) + (mode == "wrongcreation" ? 1 : 0))));
        o->setProperty("revision", juce::int64(revision)); o->setProperty("phase", phase); o->setProperty("terminal", terminal);
        o->setProperty("error", 0); o->setProperty("reason", ""); o->setProperty("sessionSnapshotSaved", mode == "badsaved");
        o->setProperty("stopEvent", mode == "foreign" ? config["foreignEvent"] : juce::var(stop.h ? stopName : juce::String{}));
        if (mode == "wrongnamespace") o->setProperty("stopEvent", stopName.replace("AuraAuthoringStop", "AuraRouteStop"));
        o->setProperty("descendantPid", juce::int64(descendantPid)); o->setProperty("nestedMember", nestedMember); return juce::var(o);
    };
    const auto initial = mode == "badphase" ? "running" : mode == "delayedstop" ? "loading" : "editing";
    if (!write(file.h, juce::JSON::toString(status(initial, false), true))) return 18;
    // Let the foreign-identity test request stop only AFTER its deliberately
    // invalid payload exists. Otherwise its 100ms stop deadline tests process
    // startup scheduling rather than status validation.
    if (mode == "foreign" && (!busyAck.h || !SetEvent(busyAck.h))) return 25;
    const auto started = GetTickCount64(); auto published = started; bool actionDone = false;
    for (;;)
    {
        const auto now = GetTickCount64();
        if (mode == "delayedstop" && !stop.h && now - started >= 150) stop.h = CreateEventW(nullptr, TRUE, FALSE, stopName.toWideCharPointer());
        if (gate.h && !actionDone && WaitForSingleObject(gate.h, 0) == WAIT_OBJECT_0)
        {
            actionDone = true;
            if (mode == "stale") { revision = 1; if (!write(file.h, juce::JSON::toString(status("stopped", true), true))) return 19; }
            if (mode == "mutated")
            { auto root = status("editing", false); root.getDynamicObject()->setProperty("reason", "changed-without-revision"); if (!write(file.h, juce::JSON::toString(root, true))) return 20; }
            if (mode == "busy")
            {
                OVERLAPPED overlap{};
                if (!LockFileEx(file.h, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap)
                    || !busyAck.h || !SetEvent(busyAck.h) || !release.h) return 21;
                WaitForSingleObject(release.h, INFINITE);
                if (!UnlockFileEx(file.h, 0, MAXDWORD, MAXDWORD, &overlap)) return 22;
            }
        }
        if (mode != "nestedhang" && stop.h && WaitForSingleObject(stop.h, 0) == WAIT_OBJECT_0)
        { ++revision; if (!write(file.h, juce::JSON::toString(status("stopped", true), true))) return 23; return 0; }
        if (now - published >= 50 && mode != "stale" && mode != "mutated")
        {
            ++revision; if (!write(file.h, juce::JSON::toString(status(stop.h ? "editing" : "loading", false), true))) return 24;
            published = now;
        }
        Sleep(1);
    }
}
