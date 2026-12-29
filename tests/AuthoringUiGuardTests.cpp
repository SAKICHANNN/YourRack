#include "AuthoringUiGuardTests.h"
#include "transport/AuthoringStatus.h"
#include "transport/RouteProcess.h"
#include <algorithm>
#include <array>
#include <cwchar>

namespace aura
{
namespace
{
constexpr UINT hangMessage = WM_APP + 41, pulseMessage = WM_APP + 42;
struct Handle
{
    HANDLE h = nullptr;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
void pump()
{
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        if (msg.message != WM_QUIT) { TranslateMessage(&msg); DispatchMessageW(&msg); }
}
template<class Predicate> bool await(Predicate predicate, DWORD limit = 8000)
{
    const auto until = GetTickCount64() + limit;
    do { pump(); if (predicate()) return true; Sleep(1); } while (GetTickCount64() < until);
    return predicate();
}
bool registerClass(const wchar_t* name, WNDPROC procedure)
{
    WNDCLASSW wc{}; wc.lpfnWndProc = procedure; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = name;
    return RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}
struct HiddenHost
{
    HWND window = nullptr; unsigned pulses = 0;
    HiddenHost()
    {
        if (registerClass(L"AuraUiGuardHiddenHost", [](HWND h, UINT message, WPARAM w, LPARAM l) -> LRESULT
        {
            if (message == WM_NCCREATE)
                SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
            auto* host = reinterpret_cast<HiddenHost*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            if (host && message == pulseMessage) { ++host->pulses; return 0; }
            return DefWindowProcW(h, message, w, l);
        })) window = CreateWindowExW(0, L"AuraUiGuardHiddenHost", L"", 0, 0, 0, 640, 480,
            nullptr, nullptr, GetModuleHandleW(nullptr), this);
    }
    ~HiddenHost() { if (window) DestroyWindow(window); }
};
struct ChildContext
{
    AuthoringStatus& status;
    HANDLE entered, blocked;
    bool ignoreStop;
    uint64_t published = 0;
    int code = 0;
};
LRESULT CALLBACK childProcedure(HWND h, UINT message, WPARAM w, LPARAM l)
{
    if (message == WM_NCCREATE)
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
    auto* context = reinterpret_cast<ChildContext*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (context && message == hangMessage)
    {
        if (context->entered) SetEvent(context->entered);
        // Deliberate test-only synchronous UI blockage. No foreground/focus API.
        WaitForSingleObject(context->blocked, INFINITE); return 0;
    }
    if (context && message == WM_TIMER)
    {
        if (!context->ignoreStop && context->status.stopRequested())
        {
            context->code = context->status.publish("stopped", 0, "fixture-cancelled", false) ? 0 : 7;
            DestroyWindow(h); PostQuitMessage(context->code); return 0;
        }
        if (GetTickCount64() - context->published >= 50)
        {
            if (!context->status.publish("editing")) { context->code = 8; DestroyWindow(h); PostQuitMessage(8); }
            context->published = GetTickCount64();
        }
        return 0;
    }
    return DefWindowProcW(h, message, w, l);
}
bool startLeaf(const juce::File& executable, Handle& process)
{
    const auto commandText = "\"" + executable.getFullPathName() + "\" --guard-leaf";
    std::wstring command(commandText.toWideCharPointer());
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(executable.getFullPathName().toWideCharPointer(), command.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) return false;
    process.h = child.hProcess; const bool resumed = ResumeThread(child.hThread) != DWORD(-1);
    CloseHandle(child.hThread);
    if (!resumed) TerminateProcess(process.h, 98);
    return resumed;
}
HWND childWindow(HWND host, DWORD pid)
{
    struct Search { DWORD pid; HWND result = nullptr; } search{pid};
    EnumChildWindows(host, [](HWND h, LPARAM p) -> BOOL
    {
        auto& s = *reinterpret_cast<Search*>(p); DWORD owner = 0;
        if (GetWindowThreadProcessId(h, &owner) && owner == s.pid) { s.result = h; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.result;
}
bool visibleTopLevel(DWORD pid)
{
    struct Search { DWORD pid; bool visible = false; } search{pid};
    EnumWindows([](HWND h, LPARAM p) -> BOOL
    {
        auto& s = *reinterpret_cast<Search*>(p); DWORD owner = 0;
        if (GetWindowThreadProcessId(h, &owner) && owner == s.pid && IsWindowVisible(h)) { s.visible = true; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.visible;
}
juce::var outcome(const RouteProcess::Snapshot& s)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("pid", juce::int64(s.processId)); o->setProperty("forced", s.forced);
    o->setProperty("reason", s.reason); o->setProperty("winError", juce::int64(s.winError));
    o->setProperty("cleanupError", juce::int64(s.cleanupError)); o->setProperty("cleanupComplete", s.cleanupComplete);
    o->setProperty("jobSnapshotsComplete", s.jobSnapshotsComplete); o->setProperty("retainedProcessesExited", s.retainedProcessesExited);
    o->setProperty("retainedDescendants", juce::int64(s.retainedDescendants));
    o->setProperty("exitCodeValid", s.exitCodeValid); o->setProperty("exitCode", juce::int64(s.exitCode));
    return juce::var(o);
}
}

bool tryRunAuthoringUiGuardFixture(const juce::StringArray& arguments, int& exitCode)
{
    const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    if (!executable.getFileNameWithoutExtension().startsWith("AuraAuthoringUiGuardFixture-")) return false;
    exitCode = 2;
    if (arguments.size() == 1 && arguments[0] == "--guard-leaf") { Sleep(INFINITE); return true; }
    if (arguments.size() != 3 || arguments[0] != "--session-authoring") return true;
    const juce::File config(arguments[1]);
    if (!config.existsAsFile() || config.getSize() <= 0 || config.getSize() >= 65536) return true;
    const auto root = juce::JSON::parse(config);
    if (!root.isObject() || root["guardFixture"].toString() != "hidden-v1"
        || !root["host"].isString() || !(root["hostPid"].isInt() || root["hostPid"].isInt64()) || !root["hostCreated"].isString()) return true;
    const auto text = root["host"].toString(); wchar_t* end = nullptr;
    const auto value = std::wcstoull(text.toWideCharPointer(), &end, 10);
    if (text.isEmpty() || !end || *end || !value || value > UINTPTR_MAX) return true;
    const auto host = reinterpret_cast<HWND>(static_cast<uintptr_t>(value)); DWORD hostPid = 0;
    Handle hostProcess;
    if (!GetWindowThreadProcessId(host, &hostPid) || hostPid != static_cast<DWORD>(static_cast<juce::int64>(root["hostPid"]))) return true;
    hostProcess.h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, hostPid);
    if (!hostProcess.h || WaitForSingleObject(hostProcess.h, 0) != WAIT_TIMEOUT
        || root["hostCreated"].toString() != juce::String(created(hostProcess.h))) return true;
    const auto context = GetWindowDpiAwarenessContext(host);
    if (!context || !AreDpiAwarenessContextsEqual(context, GetThreadDpiAwarenessContext())) return true;
    const auto mode = root["mode"].toString();
    if (mode != "cooperative" && mode != "ignore-stop" && mode != "startup-stall") return true;
    if (mode == "startup-stall") { Sleep(INFINITE); return true; }
    AuthoringStatus status;
    if (status.open(juce::File(arguments[2])).isNotEmpty()) { exitCode = 3; return true; }
    Handle entered, blocked, leaf;
    entered.h = OpenEventW(EVENT_MODIFY_STATE, FALSE, root["entered"].toString().toWideCharPointer());
    blocked.h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!entered.h || !blocked.h || (bool(root["descendant"]) && !startLeaf(executable, leaf))) { exitCode = 4; return true; }
    ChildContext data{status, entered.h, blocked.h, mode == "ignore-stop"};
    if (!registerClass(L"AuraUiGuardHiddenChild", childProcedure)) { exitCode = 5; return true; }
    const auto window = CreateWindowExW(0, L"AuraUiGuardHiddenChild", L"", WS_CHILD, 0, 0, 640, 480,
        host, nullptr, GetModuleHandleW(nullptr), &data);
    if (!window || !SetTimer(window, 1, 25, nullptr) || !status.publish("editing"))
    { if (window) DestroyWindow(window); exitCode = 6; return true; }
    MSG message{}; BOOL next;
    while ((next = GetMessageW(&message, nullptr, 0, 0)) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    exitCode = next < 0 ? 9 : data.code; return true;
}

juce::var runAuthoringUiGuardTests(const juce::File& executable, const juce::File& evidenceDirectory)
{
    juce::Array<juce::var> checks, diagnostics; int failed = 0; bool allRecovered = true;
    auto check = [&](const juce::String& name, bool passed)
    {
        auto* o = new juce::DynamicObject(); o->setProperty("name", name); o->setProperty("passed", passed);
        checks.add(juce::var(o)); if (!passed) ++failed;
    };
    const auto directory = evidenceDirectory.getChildFile("ui-guard-" + juce::Uuid().toString());
    const auto fixture = directory.getChildFile("AuraAuthoringUiGuardFixture-" + juce::Uuid().toString() + ".exe");
    HiddenHost host; Handle sentinel;
    bool staged = directory.createDirectory().wasOk() && executable.copyFileTo(fixture);
    check("stage same-binary guard fixture", staged);
    if (staged)
    {
        const bool sameBytes = executable.hasIdenticalContentTo(fixture);
        check("staged fixture bytes match the executing binary", sameBytes); staged &= sameBytes;
        // Copy only loaded app-local CRT modules. System modules stay in their
        // ordinary loader location; no redistributable install or broad bundle.
        for (const auto* name : {L"vcruntime140.dll", L"vcruntime140_1.dll", L"msvcp140.dll", L"msvcp140_1.dll",
            L"msvcp140_2.dll", L"concrt140.dll", L"ucrtbase.dll", L"vcruntime140d.dll", L"vcruntime140_1d.dll",
            L"msvcp140d.dll", L"ucrtbased.dll"})
        {
            const auto module = GetModuleHandleW(name); if (!module) continue;
            wchar_t path[32768]{}; const auto length = GetModuleFileNameW(module, path, 32768);
            if (!length || length >= 32768) { check("resolve loaded CRT module", false); staged = false; continue; }
            const juce::File source{juce::String(path)};
            if (source.getParentDirectory() != executable.getParentDirectory()) continue;
            const auto target = directory.getChildFile(source.getFileName());
            const bool identical = source.copyFileTo(target) && source.hasIdenticalContentTo(target);
            check("stage byte-identical app-local runtime " + source.getFileName(), identical); staged &= identical;
            auto* observation = new juce::DynamicObject(); observation->setProperty("module", source.getFileName());
            observation->setProperty("source", source.getFullPathName()); observation->setProperty("bytes", source.getSize());
            observation->setProperty("identicalBytes", identical); diagnostics.add(juce::var(observation));
        }
    }
    check("host never creates a visible top-level window", host.window && !IsWindowVisible(host.window));
    if (staged && host.window)
    {
        check("start independent non-authoring sentinel", startLeaf(fixture, sentinel));
        RouteProcess owner; unsigned serial = 0;
        auto config = [&](const char* mode, bool descendant, const juce::String& event)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("guardFixture", "hidden-v1"); o->setProperty("mode", mode); o->setProperty("descendant", descendant);
            o->setProperty("host", juce::String(juce::uint64(reinterpret_cast<uintptr_t>(host.window))));
            o->setProperty("hostPid", juce::int64(GetCurrentProcessId())); o->setProperty("hostCreated", juce::String(created(GetCurrentProcess())));
            o->setProperty("entered", event);
            const auto file = directory.getChildFile(juce::String(++serial) + "-config.json");
            check("write fresh fixture config", file.replaceWithText(juce::JSON::toString(juce::var(o)))); return file;
        };
        auto active = [&]
        {
            return await([&] { const auto s = owner.poll(); return s.phase == RouteProcess::Phase::active || owner.terminal(); })
                && owner.snapshot().phase == RouteProcess::Phase::active;
        };
        auto completed = [&](HANDLE retained)
        {
            const bool terminal = await([&] { const auto s = owner.poll(); return owner.terminal() && !s.cleanupPending; });
            const auto& s = owner.snapshot();
            const bool recovered = terminal && s.cleanupComplete && !s.cleanupError && s.jobSnapshotsComplete
                && s.retainedProcessesExited && retained && WaitForSingleObject(retained, 0) == WAIT_OBJECT_0;
            diagnostics.add(outcome(s)); allRecovered &= recovered; return recovered;
        };
        auto eventName = [] { return "Local\\AuraUiGuardEntered-" + juce::Uuid().toString(); };
        auto retainedRoot = [&] { return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, owner.snapshot().processId); };
        // Ordinary stop must remain truthful and release duplicates before cleanupComplete.
        {
            const auto name = eventName(); Handle entered; entered.h = CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer());
            const auto file = config("cooperative", false, name), status = directory.getChildFile("normal-status.json");
            const bool launched = owner.launchAuthoring(fixture, file, status, 4000, 1000, true);
            check("opt-in owner starts guarded child", launched && active());
            Handle root; root.h = retainedRoot(); owner.requestStop();
            check("cooperative cancel releases guard and completes exact barrier", completed(root.h) && !owner.snapshot().forced
                && owner.snapshot().phase == RouteProcess::Phase::stopped && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 0);
        }
        if (owner.snapshot().cleanupComplete)
        {
            const auto name = eventName(); Handle entered; entered.h = CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer());
            const auto file = config("startup-stall", false, name); const auto before = GetTickCount64();
            const bool launched = owner.launchAuthoring(fixture, file, directory.getChildFile("startup-stall-status.json"), 200, 3000, true);
            Handle root; root.h = retainedRoot();
            check("guard release preserves immediate startup timeout instead of adding stop grace", launched && completed(root.h)
                && owner.snapshot().forced && owner.snapshot().reason == "authoring-startup-timeout"
                && GetTickCount64() - before < 1500);
        }
        // Deliberately block this hidden host UI thread; no other thread polls owner.
        for (const bool fixedStop : {false, true})
        {
            if (!owner.snapshot().cleanupComplete) break;
            const auto name = eventName(); Handle entered; entered.h = CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer());
            const auto file = config(fixedStop ? "ignore-stop" : "cooperative", true, name);
            const auto status = directory.getChildFile(fixedStop ? "stop-blocked-status.json" : "ui-blocked-status.json");
            const bool launched = owner.launchAuthoring(fixture, file, status, 4000, 250, true);
            const bool ready = launched && active(); check("guarded synchronous-wait fixture reaches real editing", ready);
            Handle root; root.h = retainedRoot();
            const auto window = ready ? childWindow(host.window, owner.snapshot().processId) : nullptr;
            DWORD pid = 0; if (window) GetWindowThreadProcessId(window, &pid);
            check("fault target is exact owned hidden child HWND", window && pid == owner.snapshot().processId
                && GetParent(window) == host.window && (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)
                && !IsWindowVisible(window) && !visibleTopLevel(pid));
            const auto before = GetTickCount64(); const auto pulses = host.pulses;
            if (window)
            {
                if (fixedStop) owner.requestStop(); else owner.poll();
                PostMessageW(host.window, pulseMessage, 0, 0);
                SendMessageW(window, hangMessage, 0, 0); // Intentionally no positive timeout: guard must recover it.
            }
            const auto elapsed = GetTickCount64() - before; pump();
            check("fixture confirms synchronous child wait was entered", entered.h && WaitForSingleObject(entered.h, 0) == WAIT_OBJECT_0);
            check("hidden owner dispatch resumes after independent guard termination", window && host.pulses > pulses);
            check("guard keeps exact root and descendant cleanup evidence", completed(root.h) && owner.snapshot().forced
                && owner.snapshot().retainedDescendants >= 1
                && owner.snapshot().reason == (fixedStop ? "authoring-stop-guard" : "authoring-ui-poll-watchdog"));
            check(fixedStop ? "fixed stop grace wins over UI freshness" : "UI freshness expires without owner polling",
                elapsed >= (fixedStop ? 150u : 3500u) && elapsed < (fixedStop ? 2500u : 8000u));
            check("independent sentinel remains alive after authoring force", sentinel.h && WaitForSingleObject(sentinel.h, 0) == WAIT_TIMEOUT);
        }
        // A later generation has no leftover guard targeting its predecessor.
        if (owner.snapshot().cleanupComplete)
        {
            const auto name = eventName(); Handle entered; entered.h = CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer());
            const auto file = config("cooperative", false, name);
            const bool launched = owner.launchAuthoring(fixture, file, directory.getChildFile("legacy-status.json"), 4000, 1000);
            check("legacy call remains guard-disabled in a new generation", launched && active());
            Handle root; root.h = retainedRoot();
            if (launched) Sleep(4300); // Child keeps publishing; UI polling is intentionally absent.
            check("guard-disabled child survives longer than UI freshness", root.h && WaitForSingleObject(root.h, 0) == WAIT_TIMEOUT);
            owner.poll(); owner.requestStop();
            check("legacy generation still cancels without a forced outcome", completed(root.h) && !owner.snapshot().forced);
        }
        if (sentinel.h)
        {
            check("test recovers its own independent sentinel", TerminateProcess(sentinel.h, 0)
                && WaitForSingleObject(sentinel.h, 3000) == WAIT_OBJECT_0);
        }
    }
    auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("diagnostics", diagnostics);
    result->setProperty("failed", failed); result->setProperty("allRecovered", allRecovered);
    result->setProperty("scope", "Hidden HWND synchronous-wait recovery with same-binary controlled fixture, exact authoring Job/retained HANDLE cleanup and legacy compatibility; no audio, plugins, visible interaction or general input-hang qualification.");
    return juce::var(result);
}
}
