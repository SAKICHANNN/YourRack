#include <juce_core/juce_core.h>
#include <windows.h>
#include <objbase.h>
#include "transport/GraphRequest.h"

namespace
{
struct Handle { HANDLE h = nullptr; ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{}; if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
std::wstring eventName()
{
    GUID id{}; wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, 40)) return {};
    return L"Local\\AuraRouteStop-" + std::to_wstring(GetCurrentProcessId()) + L"-" + text;
}
bool write(HANDLE file, const juce::String& json)
{
    OVERLAPPED overlap{};
    const auto deadline = GetTickCount64() + 100;
    while (!LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap))
    {
        const DWORD error = GetLastError();
        if ((error != ERROR_LOCK_VIOLATION && error != ERROR_IO_PENDING) || GetTickCount64() >= deadline) return false;
        Sleep(1); // Fixture only; match the producer's finite final-write retry.
    }
    LARGE_INTEGER beginning{}; DWORD written = 0; const auto bytes = static_cast<DWORD>(json.getNumBytesAsUTF8());
    const bool ok = SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN) && WriteFile(file, json.toRawUTF8(), bytes, &written, nullptr)
        && written == bytes && SetEndOfFile(file);
    UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap); return ok;
}
}
// Test-only fixed basename modes; production always launches its normal CLI.
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--nested-child") { Sleep(INFINITE); return 0; }
    if (argc != 4 || std::wstring(argv[1]) != L"--system-route") return 2;
    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
    if (!length || length >= 32768) return 3;
    const auto stem = juce::File(juce::String(executable)).getFileNameWithoutExtension();
    const auto mode = stem.fromLastOccurrenceOf("-", false, false);
    juce::var config; if (juce::JSON::parse(juce::File(argv[2]).loadFileAsString(), config).failed()) return 4;
    if (mode == "startuphang") { Sleep(INFINITE); return 0; }
    // Attempt before creating fixture handles; the real parent event itself is
    // also checked by the test, avoiding conclusions from a numeric alias.
    const bool inherited = mode == "inherit" && SetEvent(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(static_cast<juce::int64>(config["inheritedHandle"])))) != FALSE;
    Handle file{CreateFileW(argv[3], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.h == INVALID_HANDLE_VALUE) return 5;
    if (mode == "malformed") { if (!write(file.h, "{")) return 6; Sleep(INFINITE); return 0; }
    const auto stopName = eventName(); if (stopName.empty()) return 7;
    Handle stop;
    if (mode != "nostopevent" && mode != "delayedstop") stop.h = CreateEventW(nullptr, TRUE, FALSE, stopName.c_str());
    Handle gate, busyAck, release;
    auto openEvent = [&](const char* key, DWORD access) -> HANDLE
    { const auto name = config[key].toString(); return name.isEmpty() ? nullptr : OpenEventW(access, FALSE, name.toWideCharPointer()); };
    gate.h = openEvent("gate", SYNCHRONIZE); busyAck.h = openEvent("busyAck", EVENT_MODIFY_STATE); release.h = openEvent("release", SYNCHRONIZE);
    Handle nested; DWORD descendantPid = 0; bool nestedMember = false;
    if (mode == "nestedstop" || mode == "nestedhang" || mode == "descendant")
    {
        nested.h = CreateJobObjectW(nullptr, nullptr);
        if (!nested.h) return 8;
        if (mode == "nestedstop")
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{}; limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(nested.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return 9;
        }
        std::wstring command = L"\"" + std::wstring(executable) + L"\" --nested-child";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        if (!CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
            nullptr, nullptr, &startup, &child)) return 10;
        Handle process{child.hProcess}, thread{child.hThread}; descendantPid = child.dwProcessId;
        BOOL belongs = FALSE;
        if (!AssignProcessToJobObject(nested.h, process.h) || !IsProcessInJob(process.h, nested.h, &belongs)
            || !belongs || ResumeThread(thread.h) == static_cast<DWORD>(-1)) return 11;
        nestedMember = true;
    }
    uint64_t revision = mode == "stale" ? 2 : 1;
    uint64_t graphSequence = 0;
    auto status = [&](const char* phase, bool terminal)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty("schema", "aura-system-route-v1"); o->setProperty("revision", juce::int64(revision));
        o->setProperty("ownerPid", mode == "foreign" ? config["foreignPid"] : juce::var(juce::int64(GetCurrentProcessId())));
        o->setProperty("ownerCreated", mode == "foreign" ? config["foreignCreated"] : juce::var(juce::String(created(GetCurrentProcess()) + (mode == "wrongcreation" ? 1 : 0))));
        o->setProperty("stopEvent", mode == "foreign" ? config["foreignEvent"] : juce::var(stop.h ? juce::String(stopName.c_str()) : juce::String{}));
        o->setProperty("phase", phase); o->setProperty("terminal", terminal); o->setProperty("error", 0); o->setProperty("reason", "");
        o->setProperty("descendantPid", juce::int64(descendantPid)); o->setProperty("nestedMember", nestedMember); o->setProperty("inheritSucceeded", inherited);
        if (mode == "graph" || mode == "legacygraph")
        {
            o->setProperty("graphSequence", juce::String(std::to_string(graphSequence)));
            o->setProperty("graphPhase", graphSequence ? "rejected" : "idle");
            if (mode == "graph") o->setProperty("graphHandoffCapability", aura::graphHandoffCapability);
        }
        return juce::var(o);
    };
    if (!write(file.h, juce::JSON::toString(status(mode == "badphase" ? "unknown-phase" : mode == "delayedstop" ? "validating" : "running", false), true))) return 12;
    if (mode == "hangterminal" || mode == "terminalexit23")
    {
        ++revision; if (!write(file.h, juce::JSON::toString(status("stopped", true), true))) return 13;
        if (mode == "hangterminal") { Sleep(INFINITE); return 0; }
        if (!gate.h) return 20;
        // The test first observes stopped/error0 and this live exact root,
        // then releases the owned test event for the contrary exit23 result.
        while (WaitForSingleObject(gate.h, 0) != WAIT_OBJECT_0) Sleep(1);
        ExitProcess(23);
    }
    const auto started = GetTickCount64(); auto published = started; bool actionDone = false;
    while (true)
    {
        const auto now = GetTickCount64();
        if (mode == "graph")
        {
            juce::var request;
            const auto next = aura::graphRequestFile(juce::File(argv[3]).getParentDirectory(), graphSequence + 1);
            if (aura::readGraphFile(next, request) == 0
                && aura::graphRequestIdentity(request, graphSequence + 1, GetCurrentProcessId(), created(GetCurrentProcess()))) ++graphSequence;
        }
        if (mode == "crash259" && now - started >= 150) ExitProcess(259);
        if (mode == "delayedstop" && !stop.h && now - started >= 150) stop.h = CreateEventW(nullptr, TRUE, FALSE, stopName.c_str());
        if (gate.h && !actionDone && WaitForSingleObject(gate.h, 0) == WAIT_OBJECT_0)
        {
            actionDone = true;
            if (mode == "stale") { revision = 1; if (!write(file.h, juce::JSON::toString(status("stopped", true), true))) return 14; }
            if (mode == "mutated")
            { auto root = status("running", false); root.getDynamicObject()->setProperty("reason", "changed-without-revision"); if (!write(file.h, juce::JSON::toString(root, true))) return 15; }
            if (mode == "busy")
            {
                OVERLAPPED overlap{};
                if (!LockFileEx(file.h, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap)) return 16;
                if (!busyAck.h || !SetEvent(busyAck.h) || !release.h) return 17;
                // Intentionally blocked test writer; the desktop owner's poll
                // must return while this lawful exclusive lock is held.
                WaitForSingleObject(release.h, INFINITE);
                UnlockFileEx(file.h, 0, MAXDWORD, MAXDWORD, &overlap);
            }
        }
        const bool ignoresStop = mode == "hang" || mode == "nestedhang" || mode == "foreign" || mode == "nostopevent" || mode == "badphase";
        if (!ignoresStop && stop.h && WaitForSingleObject(stop.h, 0) == WAIT_OBJECT_0)
        { ++revision; if (!write(file.h, juce::JSON::toString(status("stopped", true), true))) return 18; return 0; }
        if (now - published >= 50 && mode != "stale" && mode != "mutated")
        {
            ++revision; if (!write(file.h, juce::JSON::toString(status(stop.h ? "running" : "validating", false), true))) return 19;
            published = now;
        }
        Sleep(1);
    }
}
