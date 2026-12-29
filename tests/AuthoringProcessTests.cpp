#include "transport/AuthoringStatus.h"
#include "transport/RouteProcess.h"
#include "transport/SystemRoute.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
using aura::RouteProcess;
struct Result { juce::String name; bool passed; };
std::vector<Result> results;
bool allRecovered = true;
uint64_t maximumPollMs = 0;
struct Handle
{
    HANDLE h = nullptr;
    explicit Handle(HANDLE handle = nullptr) : h(handle) {}
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete; Handle& operator=(const Handle&) = delete;
};
void check(const char* name, bool passed) { results.push_back({name, passed}); }
juce::var object() { return juce::var(new juce::DynamicObject()); }
bool save(const juce::File& file, const juce::var& root) { return file.replaceWithText(juce::JSON::toString(root, true)); }
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{}; if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
juce::String eventName(const wchar_t* prefix)
{ return juce::String(aura::transport::WorkerProcess::uniqueLocalName(prefix).c_str()); }
template<class F> bool await(F predicate, DWORD timeout = 5000)
{
    const auto before = GetTickCount64();
    do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() - before < timeout);
    return predicate();
}
RouteProcess::Snapshot poll(RouteProcess& owner)
{
    const auto before = GetTickCount64(); auto result = owner.poll();
    maximumPollMs = std::max(maximumPollMs, GetTickCount64() - before); return result;
}
bool active(RouteProcess& owner)
{
    return await([&] { const auto s = poll(owner); return s.phase == RouteProcess::Phase::active || owner.terminal(); })
        && owner.snapshot().phase == RouteProcess::Phase::active;
}
HANDLE retain(RouteProcess& owner)
{ return OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.snapshot().processId); }
bool completed(RouteProcess& owner, HANDLE root, DWORD timeout = 5000)
{
    const bool ended = await([&] { poll(owner); return owner.terminal() && !owner.snapshot().cleanupPending; }, timeout);
    const auto& s = owner.snapshot();
    const bool recovered = ended && s.cleanupComplete && !s.cleanupError && s.jobSnapshotsComplete && s.retainedProcessesExited
        && root && WaitForSingleObject(root, 0) == WAIT_OBJECT_0;
    allRecovered &= recovered; return recovered;
}
bool retained(const RouteProcess::Snapshot& s, DWORD pid)
{
    const auto end = s.retainedProcessIds.begin() + s.retainedIdentityCount;
    return std::find(s.retainedProcessIds.begin(), end, pid) != end;
}
juce::var outcome(const RouteProcess::Snapshot& s)
{
    auto root = object(); auto* o = root.getDynamicObject();
    o->setProperty("pid", juce::int64(s.processId)); o->setProperty("ownerCreated", juce::String(s.ownerCreated));
    o->setProperty("ownerPhase", int(s.phase)); o->setProperty("status", s.routeStatus); o->setProperty("revision", juce::int64(s.statusRevision));
    o->setProperty("forced", s.forced); o->setProperty("exitCodeValid", s.exitCodeValid); o->setProperty("exitCode", juce::int64(s.exitCode));
    o->setProperty("winError", juce::int64(s.winError)); o->setProperty("reason", s.reason); o->setProperty("cleanupError", juce::int64(s.cleanupError));
    o->setProperty("cleanupComplete", s.cleanupComplete); o->setProperty("cleanupPending", s.cleanupPending);
    o->setProperty("cleanupDeadlineExpired", s.cleanupDeadlineExpired); o->setProperty("jobSnapshotsComplete", s.jobSnapshotsComplete);
    o->setProperty("retainedProcessesExited", s.retainedProcessesExited); o->setProperty("retainedDescendants", juce::int64(s.retainedDescendants));
    return root;
}
}
// FIXTURE APP REPORT_JSON. Offline child ownership and real invalid-config
// authoring CLI; never opens an audio stream, installs or loads a driver.
int wmain(int argc, wchar_t** argv)
{
    if (argc != 4) return 2;
    const juce::File fixture(argv[1]), app(argv[2]), reportFile(argv[3]);
    const auto directory = reportFile.getParentDirectory().getChildFile("authoring owner " + juce::Uuid().toString());
    check("setup isolated authoring test directory", directory.createDirectory().wasOk());
    int serial = 0; DWORD beforeHandles = 0, afterHandles = 0; juce::String setupError;
    juce::Array<juce::var> diagnostics;
    auto path = [&](const char* name) { return directory.getChildFile(juce::String(++serial) + " " + name); };
    auto config = [&](const juce::var& root = juce::var{})
    { const auto file = path("config.json"); check("write fresh authoring fixture configuration", save(file, root.isObject() ? root : object())); return file; };
    auto stage = [&](const char* mode)
    {
        const auto file = directory.getChildFile("AuraAuthoringLifecycle-" + juce::String(mode) + ".exe");
        const bool copied = fixture.copyFileTo(file); check("stage controlled authoring fixture", copied);
        if (!copied) throw std::runtime_error("Fixture staging failed."); return file;
    };
    try
    {
        if (!directory.isDirectory()) throw std::runtime_error("Test directory unavailable.");
        wchar_t ownExe[32768]{}; const DWORD ownLength = GetModuleFileNameW(nullptr, ownExe, 32768);
        check("setup exact test executable for direct stop identity", ownLength && ownLength < 32768 && created(GetCurrentProcess()) != 0);
        if (!ownLength || ownLength >= 32768) throw std::runtime_error("Own executable identity unavailable.");
        const juce::File ownExecutable{juce::String(ownExe)};
        // Actual publisher contracts, including normal lawful reader contention.
        {
            const auto statusFile = path("publisher.json"), unusedFile = path("unused.json");
            aura::AuthoringStatus writer;
            check("production publisher opens fresh status and initial loading", writer.open(statusFile).isEmpty());
            juce::String error; const auto first = aura::SystemRoute::readStatus(statusFile, error);
            check("published schema exact owner and fresh authoring stop namespace", error.isEmpty() && first["schema"].toString() == "aura-session-authoring-v1"
                && first["phase"].toString() == "loading" && !bool(first["terminal"]) && !bool(first["sessionSnapshotSaved"])
                && static_cast<juce::int64>(first["ownerPid"]) == GetCurrentProcessId() && first["ownerCreated"].toString() == juce::String(created(GetCurrentProcess()))
                && first["stopEvent"].toString().startsWith("Local\\AuraAuthoringStop-" + juce::String(GetCurrentProcessId()) + "-")
                && static_cast<juce::int64>(first["revision"]) == 1 && statusFile.getSize() > 0 && statusFile.getSize() < 65536);
            check("duplicate publisher open preserves original owner", writer.open(unusedFile).isNotEmpty() && !unusedFile.exists());
            aura::AuthoringStatus collision;
            check("publisher CREATE_NEW collision preserves original bytes", collision.open(statusFile).isNotEmpty()
                && aura::SystemRoute::readStatus(statusFile, error)["revision"] == first["revision"]);
            check("unknown authoring phase rejected before publication", !writer.publish("running"));
            check("saved claim rejected before stopped phase", !writer.publish("editing", 0, {}, true));
            check("saved claim rejected with error", !writer.publish("stopped", 7, "failure", true));
            check("valid editing heartbeat advances revision", writer.publish("editing")
                && static_cast<juce::int64>(aura::SystemRoute::readStatus(statusFile, error)["revision"]) == 2);
            Handle reader(CreateFileW(statusFile.getFullPathName().toWideCharPointer(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            OVERLAPPED overlap{}; const bool locked = reader.h != INVALID_HANDLE_VALUE
                && LockFileEx(reader.h, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap);
            check("setup lawful shared reader lock", locked);
            const auto before = GetTickCount64(); const bool deferred = writer.publish("saving");
            const auto elapsed = GetTickCount64() - before;
            const auto during = aura::SystemRoute::readStatus(statusFile, error);
            check("normal lock contention defers without failure or partial rewrite", locked && deferred && elapsed < 100
                && error.isEmpty() && during["phase"].toString() == "editing" && static_cast<juce::int64>(during["revision"]) == 2);
            if (locked) UnlockFileEx(reader.h, 0, MAXDWORD, MAXDWORD, &overlap);
            check("next heartbeat uses a fresh monotonic revision", writer.publish("saving")
                && static_cast<juce::int64>(aura::SystemRoute::readStatus(statusFile, error)["revision"]) == 4);
            check("system route signal cannot target authoring namespace", !aura::SystemRoute::signalStop(statusFile, ownExecutable, error) && !writer.stopRequested());
            check("wrong executable cannot signal authoring owner", !aura::AuthoringStatus::signalStop(statusFile, app, error) && !writer.stopRequested());
            const auto alias = path("owned-executable-alias.exe");
            const auto copied = path("owned-executable-copy.exe");
            check("setup executable identity regression paths", CreateHardLinkW(alias.getFullPathName().toWideCharPointer(),
                ownExecutable.getFullPathName().toWideCharPointer(), nullptr) && ownExecutable.copyFileTo(copied));
            check("identical executable copy is not the running owner file", !aura::AuthoringStatus::signalStop(statusFile, copied, error)
                && !writer.stopRequested());
            check("same executable file under another path signals exact owner", aura::AuthoringStatus::signalStop(statusFile, alias, error)
                && writer.stopRequested());
            check("authoring exact owner cooperative stop signal", aura::AuthoringStatus::signalStop(statusFile, ownExecutable, error) && writer.stopRequested());
            check("terminal saved publication preserves truthful state", writer.publish("stopped", 0, {}, true));
            const auto terminal = aura::SystemRoute::readStatus(statusFile, error);
            check("terminal saved status advances and pins same event", error.isEmpty() && terminal["phase"].toString() == "stopped" && bool(terminal["terminal"])
                && bool(terminal["sessionSnapshotSaved"]) && terminal["stopEvent"] == first["stopEvent"] && static_cast<juce::int64>(terminal["revision"]) == 5);
            check("terminal publication cannot resume or be signaled", !writer.publish("editing") && !aura::AuthoringStatus::signalStop(statusFile, ownExecutable, error));
        }
        {
            const auto statusFile = path("terminal busy publisher.json"); aura::AuthoringStatus writer;
            check("setup terminal reader contention publisher", writer.open(statusFile).isEmpty());
            Handle reader(CreateFileW(statusFile.getFullPathName().toWideCharPointer(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            OVERLAPPED overlap{}; const bool locked = reader.h != INVALID_HANDLE_VALUE
                && LockFileEx(reader.h, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap);
            const auto before = GetTickCount64(); const bool published = writer.publish("stopped"); const auto elapsed = GetTickCount64() - before;
            check("terminal lock failure has a finite retry and stays failed", locked && !published && elapsed < 1000);
            if (locked) UnlockFileEx(reader.h, 0, MAXDWORD, MAXDWORD, &overlap);
            juce::String error; const auto wire = aura::SystemRoute::readStatus(statusFile, error);
            check("failed terminal write never invents saved or terminal status", !writer.publish("stopped") && error.isEmpty()
                && wire["phase"].toString() == "loading" && !bool(wire["terminal"]) && !bool(wire["sessionSnapshotSaved"]));
        }
        const auto normal = stage("stop"), delayed = stage("delayedstop"), startupHang = stage("startuphang"), hang = stage("hang");
        const auto hangTerminal = stage("hangterminal"), terminalExit = stage("terminalexit23"), crash = stage("crash259");
        const auto foreign = stage("foreign"), wrongCreation = stage("wrongcreation"), wrongSchema = stage("wrongschema");
        const auto malformed = stage("malformed"), badPhase = stage("badphase"), badSaved = stage("badsaved"), wrongNamespace = stage("wrongnamespace");
        const auto stale = stage("stale"), mutated = stage("mutated"), busy = stage("busy");
        const auto nestedStop = stage("nestedstop"), nestedHang = stage("nestedhang"), descendant = stage("descendant");
        RouteProcess owner; const auto baseConfig = config();
        const auto existing = path("existing.json"); existing.replaceWithText("foreign-preserved");
        check("existing authoring status rejected before spawn", !owner.launchAuthoring(normal, baseConfig, existing)
            && owner.snapshot().cleanupComplete && !owner.snapshot().processId && existing.loadFileAsString() == "foreign-preserved");
        {
            const auto status = path("normal.json"); check("strong typed authoring launch starts actual child", owner.launchAuthoring(normal, baseConfig, status, 3000, 1000));
            Handle root(retain(owner)); check("authoring editing phase accepted without audio semantics", active(owner)
                && owner.snapshot().routeStatus["schema"].toString() == "aura-session-authoring-v1" && owner.snapshot().routeStatus["phase"].toString() == "editing");
            const auto previous = owner.snapshot();
            check("duplicate authoring launch preserves owned identity", !owner.launchAuthoring(normal, baseConfig, path("duplicate.json"))
                && owner.snapshot().processId == previous.processId && owner.snapshot().ownerCreated == previous.ownerCreated);
            check("default system launch also refuses live authoring ownership", !owner.launch(normal, baseConfig, path("duplicate system.json"))
                && owner.snapshot().processId == previous.processId);
            owner.requestStop(); owner.requestStop();
            check("authoring cancel is cooperative idempotent and fully reclaimed", completed(owner, root.h) && owner.snapshot().stopSignalSent
                && !owner.snapshot().forced && owner.snapshot().phase == RouteProcess::Phase::stopped && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 0
                && owner.snapshot().routeStatus["phase"].toString() == "stopped" && !bool(owner.snapshot().routeStatus["sessionSnapshotSaved"]));
            diagnostics.add(outcome(owner.snapshot()));
            check("completed authoring restart gets a fresh process status epoch", owner.launchAuthoring(normal, baseConfig, path("restart.json"), 3000, 1000)
                && owner.snapshot().routeStatus.isVoid() && !owner.snapshot().statusRevision && owner.snapshot().ownerCreated != previous.ownerCreated);
            Handle next(retain(owner)); check("restarted authoring publishes new identity", active(owner)); owner.requestStop();
            check("fresh authoring epoch completes independently", completed(owner, next.h) && !owner.snapshot().forced);
        }
        {
            check("authoring stop before event publication launches", owner.launchAuthoring(delayed, config(), path("delayed.json"), 2000, 1000));
            Handle root(retain(owner)); owner.requestStop();
            check("early stop retries loading until event available", completed(owner, root.h) && owner.snapshot().stopSignalSent && !owner.snapshot().forced && owner.snapshot().exitCode == 0);
        }
        {
            check("authoring startup hang launches", owner.launchAuthoring(startupHang, config(), path("startup hang.json"), 200, 100));
            Handle root(retain(owner));
            check("missing authoring status reaches bounded startup force", completed(owner, root.h) && owner.snapshot().forced && owner.snapshot().exitCode == 99
                && owner.snapshot().reason == "authoring-startup-timeout"); diagnostics.add(outcome(owner.snapshot()));
        }
        {
            check("unresponsive authoring root launches", owner.launchAuthoring(hang, config(), path("hang.json"), 2000, 100));
            Handle root(retain(owner)); check("hang root has valid authoring identity", active(owner)); owner.requestStop();
            check("unresponsive authoring stop forces only private job", completed(owner, root.h) && owner.snapshot().forced && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 99);
        }
        {
            check("authoring terminal hang launches", owner.launchAuthoring(hangTerminal, config(), path("terminal hang.json"), 2000, 150));
            Handle root(retain(owner)); const bool terminal = await([&] { const auto s = poll(owner); return !s.routeStatus.isVoid() && bool(s.routeStatus["terminal"]); });
            check("authoring terminal JSON never releases live root", terminal && root.h && WaitForSingleObject(root.h, 0) == WAIT_TIMEOUT
                && owner.snapshot().cleanupPending && !owner.snapshot().cleanupComplete && !owner.terminal());
            check("live root after authoring terminal is bounded by own job", completed(owner, root.h) && owner.snapshot().forced && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 99);
            diagnostics.add(outcome(owner.snapshot()));
        }
        {
            const auto gateName = eventName(L"AuraAuthoringTestTerminalExit"); Handle gate(CreateEventW(nullptr, TRUE, FALSE, gateName.toWideCharPointer()));
            auto root = object(); root.getDynamicObject()->setProperty("gate", gateName);
            check("authoring contrary terminal exit fixture launches", owner.launchAuthoring(terminalExit, config(root), path("terminal exit.json"), 2000, 1000));
            Handle child(retain(owner));
            check("stopped authoring JSON observed while exact root remains live", await([&] { const auto s = poll(owner); return !s.routeStatus.isVoid() && bool(s.routeStatus["terminal"]); })
                && child.h && WaitForSingleObject(child.h, 0) == WAIT_TIMEOUT && !owner.snapshot().cleanupComplete);
            check("release owned contrary-exit gate", gate.h && SetEvent(gate.h));
            check("terminal error0 cannot mask exact root exit23", completed(owner, child.h) && owner.snapshot().phase == RouteProcess::Phase::faulted
                && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 23 && !owner.snapshot().forced && owner.snapshot().winError != 0);
            diagnostics.add(outcome(owner.snapshot()));
        }
        {
            check("crash259 authoring fixture launches", owner.launchAuthoring(crash, config(), path("crash.json"), 2000, 100));
            Handle root(retain(owner));
            check("authoring exit259 is terminal by HANDLE rather than STILL_ACTIVE", completed(owner, root.h) && owner.snapshot().exitCodeValid
                && owner.snapshot().exitCode == 259 && owner.snapshot().phase == RouteProcess::Phase::faulted && !owner.snapshot().forced);
        }
        {
            const auto name = eventName(L"AuraAuthoringStop"); Handle other(CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer()));
            const auto publishedName = eventName(L"AuraAuthoringTestPublished");
            Handle published(CreateEventW(nullptr, TRUE, FALSE, publishedName.toWideCharPointer()));
            auto root = object(); root.getDynamicObject()->setProperty("foreignPid", juce::int64(GetCurrentProcessId()));
            root.getDynamicObject()->setProperty("foreignCreated", juce::String(created(GetCurrentProcess()))); root.getDynamicObject()->setProperty("foreignEvent", name);
            root.getDynamicObject()->setProperty("busyAck", publishedName);
            check("foreign authoring status fixture launches", owner.launchAuthoring(foreign, config(root), path("foreign.json"), 2000, 100));
            Handle child(retain(owner));
            check("foreign payload published before stop deadline begins", published.h && await([&] {
                return WaitForSingleObject(published.h, 0) == WAIT_OBJECT_0;
            }, 2000));
            owner.requestStop();
            check("foreign authoring status never accepted or signaled", completed(owner, child.h) && owner.snapshot().winError == ERROR_INVALID_DATA
                && owner.snapshot().routeStatus.isVoid() && !owner.snapshot().stopSignalSent && other.h && WaitForSingleObject(other.h, 0) == WAIT_TIMEOUT);
            diagnostics.add(outcome(owner.snapshot()));
        }
        for (const auto& executable : {wrongCreation, wrongSchema, malformed, badPhase, badSaved, wrongNamespace})
        {
            check("invalid authoring status fixture launches", owner.launchAuthoring(executable, config(), path("bad status.json"), 2000, 100));
            Handle root(retain(owner));
            check("schema identity phase saved and event contract faults stay unaccepted", completed(owner, root.h) && owner.snapshot().winError == ERROR_INVALID_DATA
                && owner.snapshot().forced && owner.snapshot().routeStatus.isVoid()); diagnostics.add(outcome(owner.snapshot()));
        }
        for (const auto& executable : {stale, mutated})
        {
            const auto gateName = eventName(L"AuraAuthoringTestRevision"); Handle gate(CreateEventW(nullptr, TRUE, FALSE, gateName.toWideCharPointer()));
            auto root = object(); root.getDynamicObject()->setProperty("gate", gateName); const auto status = path("revision.json");
            check("authoring revision fault fixture launches", owner.launchAuthoring(executable, config(root), status, 700, 100));
            Handle child(retain(owner)); check("revision fixture accepts first actual authoring state", active(owner)); const auto previous = owner.snapshot();
            SetEvent(gate.h);
            if (executable == stale)
            {
                check("stale terminal revision never replaces accepted authoring state", await([&] {
                    juce::String error; const auto wire = aura::SystemRoute::readStatus(status, error); poll(owner);
                    return error.isEmpty() && static_cast<juce::int64>(wire["revision"]) == 1 && bool(wire["terminal"]);
                }, 300) && previous.statusRevision == 2 && owner.snapshot().statusRevision == 2
                    && owner.snapshot().routeStatus["phase"].toString() == "editing" && !owner.snapshot().cleanupComplete);
                check("unadvanced authoring revision reaches explicit freshness watchdog", completed(owner, child.h) && owner.snapshot().forced
                    && owner.snapshot().reason == "authoring-status-watchdog");
            }
            else check("mutating one authoring revision is a protocol fault", completed(owner, child.h) && owner.snapshot().forced
                && owner.snapshot().reason == "status-revision-mutated" && owner.snapshot().routeStatus["reason"].toString().isEmpty());
        }
        {
            const auto gateName = eventName(L"AuraAuthoringTestBusy"), ackName = eventName(L"AuraAuthoringTestAck"), releaseName = eventName(L"AuraAuthoringTestRelease");
            Handle gate(CreateEventW(nullptr, TRUE, FALSE, gateName.toWideCharPointer())), ack(CreateEventW(nullptr, TRUE, FALSE, ackName.toWideCharPointer()));
            Handle release(CreateEventW(nullptr, TRUE, FALSE, releaseName.toWideCharPointer()));
            auto root = object(); auto* o = root.getDynamicObject(); o->setProperty("gate", gateName); o->setProperty("busyAck", ackName); o->setProperty("release", releaseName);
            check("lawful busy authoring writer launches", owner.launchAuthoring(busy, config(root), path("busy.json"), 4000, 1000));
            Handle child(retain(owner)); check("busy authoring first status accepted", active(owner)); SetEvent(gate.h);
            const bool locked = WaitForSingleObject(ack.h, 1000) == WAIT_OBJECT_0;
            std::thread unblock([&] { if (WaitForSingleObject(release.h, 2000) == WAIT_TIMEOUT) SetEvent(release.h); });
            const auto observed = poll(owner); const bool returnedLocked = WaitForSingleObject(release.h, 0) == WAIT_TIMEOUT;
            check("authoring poll returns while legal exclusive writer lock is held", locked && returnedLocked && !observed.winError
                && observed.phase == RouteProcess::Phase::active && !observed.cleanupComplete);
            SetEvent(release.h); unblock.join(); owner.requestStop();
            check("busy authoring lock retries to cooperative cleanup", completed(owner, child.h) && owner.snapshot().stopSignalSent && !owner.snapshot().forced);
        }
        for (const auto& executable : {nestedStop, nestedHang, descendant})
        {
            check("authoring nested job fixture launches", owner.launchAuthoring(executable, config(), path("nested.json"), 3000, executable == nestedStop ? 2000 : 100));
            Handle root(retain(owner)); const bool started = active(owner);
            const auto pid = static_cast<DWORD>(static_cast<juce::int64>(owner.snapshot().routeStatus["descendantPid"]));
            Handle child(pid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr);
            bool member = false; const DWORD membershipError = owner.queryJobMembership(child.h, member);
            check("actual authoring descendant belongs to retained outer job", started && pid && child.h && membershipError == 0 && member
                && bool(owner.snapshot().routeStatus["nestedMember"]) && WaitForSingleObject(child.h, 0) == WAIT_TIMEOUT);
            owner.requestStop(); const bool rootRecovered = completed(owner, root.h); const DWORD wait = child.h ? WaitForSingleObject(child.h, 0) : WAIT_FAILED;
            const bool barrier = rootRecovered && wait == WAIT_OBJECT_0 && retained(owner.snapshot(), pid); allRecovered &= barrier;
            check("authoring descendant exact HANDLE is signaled at cleanup return", barrier);
            DWORD code = 0; const bool exitValid = child.h && GetExitCodeProcess(child.h, &code);
            check("nested authoring force and cooperative root outcomes preserved", executable == nestedStop
                ? !owner.snapshot().forced && owner.snapshot().exitCode == 0
                : owner.snapshot().forced && exitValid && code == 99 && owner.snapshot().exitCode == (executable == descendant ? 0u : 99u));
            auto diagnostic = outcome(owner.snapshot()); auto* o = diagnostic.getDynamicObject(); o->setProperty("fixture", executable.getFileName());
            o->setProperty("fixtureDescendantPid", juce::int64(pid)); o->setProperty("descendantMember", member); o->setProperty("descendantWaitAtCleanup", juce::int64(wait));
            o->setProperty("descendantExitCodeValid", exitValid); o->setProperty("descendantExitCode", juce::int64(code)); o->setProperty("retainedFixturePid", retained(owner.snapshot(), pid));
            diagnostics.add(diagnostic);
        }
        {
            auto root = object(); root.getDynamicObject()->setProperty("schema", 0);
            check("real authoring CLI invalid config launches under owner", owner.launchAuthoring(app, config(root), path("real authoring.json"), 12000, 1000));
            Handle child(retain(owner));
            check("real authoring CLI rejects config before hardware and exits owned", completed(owner, child.h, 15000) && owner.snapshot().phase == RouteProcess::Phase::faulted
                && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 3 && !owner.snapshot().forced
                && owner.snapshot().routeStatus["schema"].toString() == "aura-session-authoring-v1" && owner.snapshot().routeStatus["phase"].toString() == "faulted"
                && static_cast<juce::int64>(owner.snapshot().routeStatus["error"]) == 3 && !bool(owner.snapshot().routeStatus["sessionSnapshotSaved"]));
            diagnostics.add(outcome(owner.snapshot()));
        }
        const bool measured = GetProcessHandleCount(GetCurrentProcess(), &beforeHandles); bool repeated = true;
        for (int i = 0; i < 6; ++i)
        {
            RouteProcess repetition; const bool started = repetition.launchAuthoring(normal, baseConfig, path("repeat.json"), 3000, 1000);
            Handle child(started ? retain(repetition) : nullptr); const bool ready = started && active(repetition); repetition.requestStop();
            repeated &= ready && completed(repetition, child.h);
        }
        allRecovered &= repeated;
        check("six fresh authoring lifetimes reclaimed", repeated);
        check("warmed authoring owner has no parent HANDLE growth", measured && GetProcessHandleCount(GetCurrentProcess(), &afterHandles) && afterHandles == beforeHandles);
        check("all authoring exact roots and retained descendants reclaimed", allRecovered);
    }
    catch (const std::exception& error)
    { setupError = error.what(); allRecovered = false; check("authoring setup failure remains visible", false); }
    auto report = object(); auto* o = report.getDynamicObject(); int failures = 0; juce::Array<juce::var> cases;
    for (const auto& result : results)
    {
        auto item = object(); item.getDynamicObject()->setProperty("name", result.name); item.getDynamicObject()->setProperty("passed", result.passed);
        cases.add(item); failures += !result.passed; std::cout << (result.passed ? "PASS " : "FAIL ") << result.name << '\n';
    }
    o->setProperty("suite", "isolated session authoring owner"); o->setProperty("count", int(results.size())); o->setProperty("failed", failures);
    o->setProperty("audioInitialized", false); o->setProperty("allRecovered", allRecovered); o->setProperty("setupError", setupError);
    o->setProperty("maxPollMilliseconds", juce::int64(maximumPollMs)); o->setProperty("beforeHandles", juce::int64(beforeHandles)); o->setProperty("afterHandles", juce::int64(afterHandles));
    o->setProperty("outcomes", diagnostics); o->setProperty("cases", cases);
    return save(reportFile, report) && !failures ? 0 : 1;
}
