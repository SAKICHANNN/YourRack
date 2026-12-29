#include "transport/RouteProcess.h"
#include "transport/SystemRoute.h"
#include "transport/GraphRequest.h"
#include <algorithm>
#include <iostream>
#include <thread>

namespace
{
using aura::RouteProcess;
struct Result { juce::String name; bool passed; };
std::vector<Result> results;
bool allRecovered = true;
uint64_t maximumPollMs = 0;
RouteProcess::Snapshot postTerminalOutcome;
RouteProcess::Snapshot terminalExitOutcome;
RouteProcess::Snapshot crashOutcome;
DWORD crashRootWait = WAIT_FAILED, crashRootExit = 0, crashRootError = 0, crashRetainError = 0;
bool crashRootExitValid = false, crashCompleted = false, crashHandleRetained = false;
uint64_t crashElapsed = 0;
struct Handle
{
    HANDLE h = nullptr;
    explicit Handle(HANDLE value = nullptr) : h(value) {}
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete; Handle& operator=(const Handle&) = delete;
};
void check(const char* name, bool passed) { results.push_back({name, passed}); }
template<class F> bool await(F predicate, DWORD timeout = 5000)
{
    const auto before = GetTickCount64();
    do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() - before < timeout);
    return predicate();
}
RouteProcess::Snapshot poll(RouteProcess& owner)
{
    const auto before = GetTickCount64(); auto snapshot = owner.poll(RouteProcess::StatusPolling::backgroundWhileActive);
    maximumPollMs = std::max(maximumPollMs, GetTickCount64() - before); return snapshot;
}
bool active(RouteProcess& owner)
{
    return await([&] { const auto s = poll(owner); return s.phase == RouteProcess::Phase::active || owner.terminal(); })
        && owner.snapshot().phase == RouteProcess::Phase::active;
}
bool completed(RouteProcess& owner, HANDLE root, DWORD timeout = 5000)
{
    const bool ended = await([&] { poll(owner); return owner.terminal() && !owner.snapshot().cleanupPending; }, timeout);
    const auto& s = owner.snapshot();
    const bool recovered = ended && s.cleanupComplete && !s.cleanupError && s.retainedProcessesExited
        && s.jobSnapshotsComplete && root && WaitForSingleObject(root, 0) == WAIT_OBJECT_0;
    allRecovered &= recovered; return recovered;
}
HANDLE retain(RouteProcess& owner) { return OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.snapshot().processId); }
bool retained(const RouteProcess::Snapshot& s, DWORD pid)
{
    const auto end = s.retainedProcessIds.begin() + s.retainedIdentityCount;
    return std::find(s.retainedProcessIds.begin(), end, pid) != end;
}
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{}; if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
juce::var object() { return juce::var(new juce::DynamicObject()); }
bool save(const juce::File& file, const juce::var& value) { return file.replaceWithText(juce::JSON::toString(value, true)); }
juce::String eventName(const wchar_t* prefix) { return juce::String(aura::transport::WorkerProcess::uniqueLocalName(prefix).c_str()); }
}
// FIXTURE APP EVIDENCE. Real CLI cases deliberately cannot pass endpoint
// preflight. Controlled executable basenames, never production fixture flags.
int wmain(int argc, wchar_t** argv)
{
    if (argc != 4) return 2;
    const juce::File fixture(argv[1]), app(argv[2]), evidence(argv[3]);
    const auto directory = evidence.getParentDirectory().getChildFile("route process " + juce::Uuid().toString());
    if (directory.createDirectory().failed()) return 3;
    auto stage = [&](const char* mode)
    {
        const auto file = directory.getChildFile("AuraRouteLifecycle-" + juce::String(mode) + ".exe");
        check("stage controlled route lifecycle executable", fixture.copyFileTo(file)); return file;
    };
    const auto normal = stage("stop"), delayed = stage("delayedstop"), startupHang = stage("startuphang");
    const auto graphFixture = stage("graph"), legacyGraphFixture = stage("legacygraph");
    const auto hang = stage("hang"), hangTerminal = stage("hangterminal"), crash = stage("crash259");
    const auto terminalExit = stage("terminalexit23");
    const auto foreign = stage("foreign"), wrongCreation = stage("wrongcreation"), malformed = stage("malformed"), badPhase = stage("badphase");
    const auto stale = stage("stale"), mutated = stage("mutated"), busy = stage("busy"), inheritance = stage("inherit");
    const auto noEvent = stage("nostopevent"), nestedStop = stage("nestedstop"), nestedHang = stage("nestedhang"), descendant = stage("descendant");
    int serial = 0;
    auto path = [&](const char* name) { return directory.getChildFile(juce::String(++serial) + " " + name); };
    auto config = [&](const juce::var& root = juce::var{})
    { const auto file = path("config.json"); check("write fresh test configuration", save(file, root.isObject() ? root : object())); return file; };
    RouteProcess owner;
    const auto baseConfig = config();
    {
        const auto status = path("legacy graph status.json");
        check("legacy route remains monitorable without handoff capability", owner.launch(legacyGraphFixture, baseConfig, status) && active(owner));
        Handle child(retain(owner)); uint64_t sequence = 99; juce::String error;
        const auto beforeFiles = status.getParentDirectory().findChildFiles(juce::File::findFiles, false, "graph-request-*").size();
        check("missing capability rejects before sequence allocation or staging", !owner.requestGraph(baseConfig, sequence, error)
            && sequence == 0 && error.isNotEmpty()
            && beforeFiles == status.getParentDirectory().findChildFiles(juce::File::findFiles, false, "graph-request-*").size());
        owner.requestStop();
        check("legacy route still stops and reclaims exact owner", completed(owner, child.h));
    }
    {
        RouteProcess graphOwner; const auto status = path("graph status.json");
        check("graph stage owner retains exact root", graphOwner.launch(graphFixture, baseConfig, status, 3000, 1000) && active(graphOwner));
        Handle root(retain(graphOwner));
        auto state = object(); state.getDynamicObject()->setProperty("schema", 1); state.getDynamicObject()->setProperty("protection", true);
        state.getDynamicObject()->setProperty("lanes", juce::Array<juce::var>{object()});
        state.getDynamicObject()->setProperty("master", object()); state.getDynamicObject()->setProperty("audio", object());
        const auto input = path("graph input.aura"); save(input, state);
        uint64_t sequence = 0, refused = 0; juce::String failure;
        check("desktop owner stages immutable fixed sequence into its exact route directory", graphOwner.requestGraph(input, sequence, failure) && sequence == 1
            && aura::graphRequestFile(status.getParentDirectory(), sequence).exists());
        check("single pending graph refuses another request", !graphOwner.requestGraph(input, refused, failure));
        check("router fixture acknowledges only matching PID creation sequence", await([&]
            { auto s = poll(graphOwner); return s.routeStatus["graphSequence"].toString() == "1"; }));
        check("rejected graph receipt permits the next fresh request", graphOwner.requestGraph(input, sequence, failure) && sequence == 2);
        check("the second receipt arrives before the in-memory edit", await([&]
            { return poll(graphOwner).routeStatus["graphSequence"].toString() == "2"; }));
        const auto dir = status.getParentDirectory();
        const auto third = aura::graphRequestFile(dir, 3);
        check("invalid graph snapshots cannot reserve or publish a request",
            !graphOwner.queueGraphEdit(object(), refused, failure, false) && !refused && !graphOwner.graphEditQueued());
        state["lanes"][0].getDynamicObject()->setProperty("label", "Before");
        check("queuing an edit reserves one sequence without submitting it",
            graphOwner.queueGraphEdit(state, sequence, failure, true) && sequence == 3
            && graphOwner.graphEditQueued() && !third.exists());
        state["lanes"][0].getDynamicObject()->setProperty("label", "After");
        using Edit = RouteProcess::EditPublication;
        check("neither a duplicate click nor an unrelated poll can publish the edit",
            !graphOwner.requestGraph(input, refused, failure)
            && !graphOwner.queueGraphEdit(state, refused, failure, true)
            && graphOwner.publishGraphEdit(4, failure) == Edit::refused && graphOwner.graphEditQueued() && !third.exists());
        Edit publication = Edit::waiting;
        juce::var written;
        check("the control owner publishes the exact frozen edit once including the panel hint",
            await([&] { poll(graphOwner); publication = graphOwner.publishGraphEdit(sequence, failure); return publication != Edit::waiting; })
            && publication == Edit::published && !graphOwner.graphEditQueued()
            && graphOwner.publishGraphEdit(sequence, failure) == Edit::refused && !aura::readGraphFile(third, written)
            && aura::graphRequestIdentity(written, 3, graphOwner.snapshot().processId, graphOwner.snapshot().ownerCreated)
            && bool(written["graphRequest"]["prepareFirstEditor"]) && !state.hasProperty("graphRequest")
            && written["lanes"][0]["label"].toString() == "Before");
        check("fixture acknowledges the published edit", await([&]
            { return poll(graphOwner).routeStatus["graphSequence"].toString() == "3"; }));
        const auto fourth = aura::graphRequestFile(dir, 4);
        check("the following edit starts with the next sequence", graphOwner.queueGraphEdit(state, sequence, failure, false) && sequence == 4);
        const auto pendingCopies = [&] { return dir.findChildFiles(juce::File::findFiles, false, "graph-request-4.aura-*.pending"); };
        check("a completed write stays private and exclusively held until the owner publishes",
            await([&] { return graphOwner.graphWritesDrained(); }) && !fourth.exists() && pendingCopies().size() == 1
            && aura::readGraphFile(pendingCopies()[0], written) == ERROR_SHARING_VIOLATION);
        graphOwner.discardGraphEdit();
        check("canceling a complete edit removes only its private copy and releases the sequence",
            pendingCopies().isEmpty() && !fourth.exists() && third.existsAsFile()
            && graphOwner.queueGraphEdit(state, sequence, failure, false) && sequence == 4);
        graphOwner.requestStop();
        check("stopping root refuses graph publication", !graphOwner.requestGraph(input, refused, failure)
            && !graphOwner.graphEditQueued() && graphOwner.publishGraphEdit(sequence, failure) == Edit::refused && !fourth.exists());
        check("graph stage root exact cleanup completes without a late publication",
            completed(graphOwner, root.h) && await([&] { return graphOwner.graphWritesDrained(); })
            && !fourth.exists() && pendingCopies().isEmpty() && third.existsAsFile());
    }
    const auto existing = path("existing.json"); existing.replaceWithText("foreign-preserved");
    check("existing status rejected without overwrite or child", !owner.launch(normal, baseConfig, existing)
        && existing.loadFileAsString() == "foreign-preserved" && owner.snapshot().processId == 0 && owner.snapshot().cleanupComplete);
    check("missing executable rejected before process creation", !owner.launch(path("missing.exe"), baseConfig, path("status.json")) && owner.snapshot().processId == 0);
    check("missing configuration rejected before process creation", !owner.launch(normal, path("missing.json"), path("status.json")) && owner.snapshot().processId == 0);
    check("zero startup budget rejected", !owner.launch(normal, baseConfig, path("status.json"), 0));
    check("unbounded stop grace rejected", !owner.launch(normal, baseConfig, path("status.json"), 1000, 10001));
    {
        const auto status = path("normal status.json");
        check("launch exact router with normal production CLI", owner.launch(normal, baseConfig, status, 3000, 1000));
        Handle root(retain(owner)); const DWORD pid = owner.snapshot().processId;
        check("route identity is retained exact HANDLE creation time", root.h && owner.snapshot().ownerCreated == created(root.h) && owner.snapshot().cleanupPending);
        check("valid owned publication makes router active", active(owner) && owner.snapshot().routeStatus["phase"].toString() == "running"
            && static_cast<juce::int64>(owner.snapshot().routeStatus["ownerPid"]) == pid);
        const auto previous = owner.snapshot();
        check("duplicate launch preserves original root and status", !owner.launch(hang, baseConfig, path("duplicate.json"))
            && owner.snapshot().processId == pid && owner.snapshot().ownerCreated == previous.ownerCreated && owner.snapshot().statusRevision == previous.statusRevision);
        owner.requestStop(); const auto stop = owner.snapshot(); owner.requestStop();
        check("requestStop is asynchronous and idempotent", stop.phase == RouteProcess::Phase::stopping
            && stop.cleanupPending && !stop.cleanupComplete && owner.snapshot().processId == pid && owner.snapshot().phase == stop.phase);
        check("cooperative event stop retains ownership through root exit", completed(owner, root.h) && owner.snapshot().phase == RouteProcess::Phase::stopped
            && owner.snapshot().stopSignalSent && !owner.snapshot().forced && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 0);
        const auto last = owner.snapshot(); owner.requestStop(); owner.poll();
        check("completed stop remains idempotent", owner.snapshot().cleanupComplete && owner.snapshot().phase == last.phase && owner.snapshot().ownerCreated == last.ownerCreated);
        check("restart cannot reuse an existing status", !owner.launch(normal, baseConfig, status) && status.existsAsFile());
        const auto fresh = path("fresh restarted status.json");
        check("manual restart launches a fresh identity and status", owner.launch(normal, baseConfig, fresh, 3000, 1000));
        Handle next(retain(owner));
        check("fresh restart has no old publication replay", owner.snapshot().routeStatus.isVoid() && owner.snapshot().statusRevision == 0
            && owner.snapshot().ownerCreated != previous.ownerCreated && active(owner));
        owner.requestStop(); check("fresh epoch cooperative cleanup", completed(owner, next.h) && !owner.snapshot().forced);
    }
    {
        check("stop before event exists launches", owner.launch(delayed, config(), path("delayed.json"), 2000, 1000));
        Handle root(retain(owner)); owner.requestStop();
        check("missing early stop event is retried until published", completed(owner, root.h) && owner.snapshot().stopSignalSent && !owner.snapshot().forced && owner.snapshot().exitCode == 0);
    }
    {
        check("startup hang launches", owner.launch(startupHang, config(), path("startup hang.json"), 200, 100));
        Handle root(retain(owner));
        check("missing status startup deadline forces only owned job", completed(owner, root.h) && owner.snapshot().forced
            && owner.snapshot().winError == ERROR_TIMEOUT && owner.snapshot().reason == "route-startup-timeout" && owner.snapshot().exitCode == 99);
    }
    for (const auto& executable : {hang, noEvent})
    {
        check("unresponsive route launches", owner.launch(executable, config(), path("unresponsive.json"), 2000, 100));
        Handle root(retain(owner)); check("unresponsive route has valid owned status", active(owner)); owner.requestStop();
        check("bounded stop forces retained own root", completed(owner, root.h) && owner.snapshot().forced && owner.snapshot().exitCode == 99 && owner.snapshot().phase == RouteProcess::Phase::faulted);
    }
    {
        check("post-terminal hang launches", owner.launch(hangTerminal, config(), path("terminal hang.json"), 2000, 150));
        Handle root(retain(owner));
        const bool terminalJSON = await([&] { const auto s = poll(owner); return !s.routeStatus.isVoid() && bool(s.routeStatus["terminal"]); });
        check("terminal JSON alone never releases live root", terminalJSON && root.h && WaitForSingleObject(root.h, 0) == WAIT_TIMEOUT
            && owner.snapshot().cleanupPending && !owner.snapshot().cleanupComplete && !owner.terminal());
        check("live root after terminal status is bounded by own-job force", completed(owner, root.h) && owner.snapshot().forced && owner.snapshot().exitCode == 99);
        postTerminalOutcome = owner.snapshot();
        std::cout << "POST_TERMINAL forced=" << postTerminalOutcome.forced << " exitValid=" << postTerminalOutcome.exitCodeValid
                  << " exit=" << postTerminalOutcome.exitCode << " winError=" << postTerminalOutcome.winError
                  << " reason=" << postTerminalOutcome.reason << " cleanupComplete=" << postTerminalOutcome.cleanupComplete
                  << " cleanupPending=" << postTerminalOutcome.cleanupPending << " deadlineExpired=" << postTerminalOutcome.cleanupDeadlineExpired
                  << " cleanupError=" << postTerminalOutcome.cleanupError << '\n';
    }
    {
        const auto gateName = eventName(L"AuraTestRouteTerminalExit"); Handle gate(CreateEventW(nullptr, TRUE, FALSE, gateName.toWideCharPointer()));
        auto root = object(); root.getDynamicObject()->setProperty("gate", gateName); const auto statusFile = path("terminal exit23.json");
        check("terminal error-zero then exit23 fixture launches", owner.launch(terminalExit, config(root), statusFile, 2000, 1000));
        Handle child(retain(owner));
        const bool sawTerminal = await([&] { const auto s = poll(owner); return !s.routeStatus.isVoid() && bool(s.routeStatus["terminal"]); });
        check("terminal exit23 gate holds root live after accepted stopped JSON", sawTerminal && child.h
            && WaitForSingleObject(child.h, 0) == WAIT_TIMEOUT && owner.snapshot().cleanupPending && !owner.snapshot().cleanupComplete
            && owner.snapshot().routeStatus["phase"].toString() == "stopped" && static_cast<juce::int64>(owner.snapshot().routeStatus["error"]) == 0);
        SetEvent(gate.h);
        check("nonzero exact root exit overrides stopped error-zero JSON", completed(owner, child.h)
            && owner.snapshot().phase == RouteProcess::Phase::faulted && owner.snapshot().winError != 0
            && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 23 && !owner.snapshot().forced);
        terminalExitOutcome = owner.snapshot(); juce::String error; const auto wire = aura::SystemRoute::readStatus(statusFile, error);
        check("fixture actually published stopped terminal error-zero before exit23", error.isEmpty() && wire["phase"].toString() == "stopped"
            && bool(wire["terminal"]) && static_cast<juce::int64>(wire["error"]) == 0
            && static_cast<juce::int64>(wire["ownerPid"]) == terminalExitOutcome.processId);
    }
    {
        check("crash259 route launches", owner.launch(crash, config(), path("crash.json"), 2000, 100));
        Handle root(retain(owner));
        crashHandleRetained = root.h != nullptr;
        if (!crashHandleRetained) crashRetainError = GetLastError();
        const auto before = GetTickCount64();
        const bool completedCrash = completed(owner, root.h);
        crashCompleted = completedCrash;
        crashElapsed = GetTickCount64() - before;
        crashOutcome = owner.snapshot();
        if (root.h)
        {
            crashRootWait = WaitForSingleObject(root.h, 0);
            if (crashRootWait == WAIT_FAILED) crashRootError = GetLastError();
            crashRootExitValid = GetExitCodeProcess(root.h, &crashRootExit) != FALSE;
            if (!crashRootExitValid && !crashRootError) crashRootError = GetLastError();
        }
        else crashRootError = ERROR_INVALID_HANDLE;
        check("terminal exit259 is handled by process HANDLE not STILL_ACTIVE", completedCrash
            && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 259 && owner.snapshot().winError != 0 && !owner.snapshot().forced);
    }
    {
        const auto name = eventName(L"AuraRouteStop"); Handle otherEvent(CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer()));
        auto root = object(); root.getDynamicObject()->setProperty("foreignPid", juce::int64(GetCurrentProcessId()));
        root.getDynamicObject()->setProperty("foreignCreated", juce::String(created(GetCurrentProcess()))); root.getDynamicObject()->setProperty("foreignEvent", name);
        check("foreign identity fixture launches", owner.launch(foreign, config(root), path("foreign.json"), 2000, 100));
        Handle child(retain(owner)); owner.requestStop();
        check("foreign status never accepted or signaled", completed(owner, child.h) && owner.snapshot().winError == ERROR_INVALID_DATA
            && owner.snapshot().routeStatus.isVoid() && !owner.snapshot().stopSignalSent && WaitForSingleObject(otherEvent.h, 0) == WAIT_TIMEOUT);
    }
    for (const auto& executable : {wrongCreation, malformed, badPhase})
    {
        check("bad route status fixture launches", owner.launch(executable, config(), path("bad status.json"), 2000, 100));
        Handle root(retain(owner));
        check("creation malformed JSON and unknown phase rejected", completed(owner, root.h) && owner.snapshot().winError == ERROR_INVALID_DATA
            && owner.snapshot().forced && owner.snapshot().routeStatus.isVoid());
    }
    {
        // Without a gate the stale-mode fixture holds revision 2 unchanged
        // until the real stop event. Warm the repeated-read path before Stop.
        const auto status = path("unchanged until stop.json");
        check("held route status is admitted before repeated reads", owner.launch(stale, baseConfig, status, 2000, 1000)
            && active(owner));
        Handle root(retain(owner));
        bool stable = true;
        for (int i = 0; i < 12; ++i)
        {
            const auto next = poll(owner);
            stable &= next.phase == RouteProcess::Phase::active && next.statusRevision == 2 && !next.winError;
        }
        owner.requestStop();
        check("unchanged publication still cooperatively stops and advances to terminal revision",
            stable && completed(owner, root.h) && owner.snapshot().stopSignalSent && !owner.snapshot().forced
            && owner.snapshot().statusRevision == 3 && owner.snapshot().phase == RouteProcess::Phase::stopped);
    }
    for (const auto& executable : {stale, mutated})
    {
        const auto gateName = eventName(L"AuraTestRouteGate"); Handle gate(CreateEventW(nullptr, TRUE, FALSE, gateName.toWideCharPointer()));
        auto root = object(); root.getDynamicObject()->setProperty("gate", gateName);
        const auto statusFile = path("revision.json");
        check("revision fault fixture launches", owner.launch(executable, config(root), statusFile, 700, 100));
        Handle child(retain(owner)); check("revision fixture first status accepted", active(owner));
        const auto prior = owner.snapshot(); SetEvent(gate.h);
        if (executable == stale)
        {
            // Read the actual published stale terminal snapshot, then ensure
            // the owner retains its accepted current revision and live root.
            const auto status = owner.snapshot().routeStatus;
            check("initial stale fixture is nonterminal revision two", prior.statusRevision == 2 && !bool(status["terminal"]));
            check("stale terminal status does not complete ownership", await([&] {
                    juce::String error; const auto wire = aura::SystemRoute::readStatus(statusFile, error); poll(owner);
                    return error.isEmpty() && static_cast<juce::int64>(wire["revision"]) == 1 && bool(wire["terminal"]);
                }, 300)
                && owner.snapshot().statusRevision == 2 && owner.snapshot().routeStatus["phase"].toString() == "running" && !owner.snapshot().cleanupComplete);
            check("unadvanced active status has an explicit watchdog", completed(owner, child.h) && owner.snapshot().reason == "route-status-watchdog" && owner.snapshot().forced);
        }
        else check("same revision content mutation is a protocol fault", completed(owner, child.h) && owner.snapshot().reason == "status-revision-mutated"
            && owner.snapshot().routeStatus["reason"].toString().isEmpty() && owner.snapshot().forced);
    }
    {
        const auto gateName = eventName(L"AuraTestRouteGate"), ackName = eventName(L"AuraTestRouteAck"), releaseName = eventName(L"AuraTestRouteRelease");
        Handle gate(CreateEventW(nullptr, TRUE, FALSE, gateName.toWideCharPointer())), ack(CreateEventW(nullptr, TRUE, FALSE, ackName.toWideCharPointer()));
        Handle release(CreateEventW(nullptr, TRUE, FALSE, releaseName.toWideCharPointer()));
        auto root = object(); root.getDynamicObject()->setProperty("gate", gateName); root.getDynamicObject()->setProperty("busyAck", ackName); root.getDynamicObject()->setProperty("release", releaseName);
        check("legal busy status fixture launches", owner.launch(busy, config(root), path("busy.json"), 4000, 1000));
        Handle child(retain(owner)); check("busy fixture first status accepted", active(owner)); SetEvent(gate.h);
        const bool locked = WaitForSingleObject(ack.h, 1000) == WAIT_OBJECT_0;
        // A bounded test-only watchdog releases a mistakenly blocking reader.
        std::thread unblock([&] { if (WaitForSingleObject(release.h, 2000) == WAIT_TIMEOUT) SetEvent(release.h); });
        const auto observed = poll(owner);
        const bool returnedWhileLocked = WaitForSingleObject(release.h, 0) == WAIT_TIMEOUT;
        check("poll returns while lawful writer lock remains held", locked && returnedWhileLocked && !observed.winError && !observed.cleanupComplete
            && observed.phase == RouteProcess::Phase::active);
        SetEvent(release.h); unblock.join();
        owner.requestStop(); check("busy status retries to cooperative owned event cleanup", completed(owner, child.h) && owner.snapshot().stopSignalSent && !owner.snapshot().forced);
    }
    {
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE}; Handle inherited(CreateEventW(&attributes, TRUE, FALSE, nullptr));
        auto root = object(); root.getDynamicObject()->setProperty("inheritedHandle", juce::int64(reinterpret_cast<ULONG_PTR>(inherited.h)));
        check("noninheritance route fixture launches", owner.launch(inheritance, config(root), path("inherit.json"), 2000, 1000));
        Handle child(retain(owner));
        check("router did not inherit parent event object", active(owner) && WaitForSingleObject(inherited.h, 0) == WAIT_TIMEOUT);
        owner.requestStop(); check("noninheritance router cleanup", completed(owner, child.h) && !owner.snapshot().forced);
    }
    juce::var nestedEvidence = juce::var(juce::Array<juce::var>{});
    for (const auto& executable : {nestedStop, nestedHang, descendant})
    {
        const DWORD grace = executable == nestedStop ? 2000 : 100;
        check("nested job fixture launches", owner.launch(executable, config(), path("nested.json"), 3000, grace));
        Handle root(retain(owner)); const bool started = active(owner);
        const DWORD pid = static_cast<DWORD>(static_cast<juce::int64>(owner.snapshot().routeStatus["descendantPid"]));
        Handle child(pid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr);
        bool member = false; const DWORD membershipError = owner.queryJobMembership(child.h, member);
        check("actual nested child belongs to retained parent route job", started && pid && child.h && WaitForSingleObject(child.h, 0) == WAIT_TIMEOUT
            && bool(owner.snapshot().routeStatus["nestedMember"]) && membershipError == 0 && member);
        owner.requestStop(); const bool recovered = completed(owner, root.h);
        const DWORD immediate = child.h ? WaitForSingleObject(child.h, 0) : WAIT_FAILED;
        DWORD exit = 0; const bool exitValid = child.h && GetExitCodeProcess(child.h, &exit);
        const bool barrier = recovered && immediate == WAIT_OBJECT_0 && retained(owner.snapshot(), pid);
        allRecovered &= barrier;
        check("owned nested descendant HANDLE signaled at cleanup return", barrier);
        check("nested cooperative or forced outcome preserved", executable == nestedStop ? !owner.snapshot().forced && owner.snapshot().exitCode == 0
            : owner.snapshot().forced && exitValid && exit == 99 && owner.snapshot().exitCode == (executable == descendant ? 0u : 99u));
        auto detail = object(); detail.getDynamicObject()->setProperty("mode", executable.getFileName());
        detail.getDynamicObject()->setProperty("pid", juce::int64(pid)); detail.getDynamicObject()->setProperty("ownedJobMember", member);
        detail.getDynamicObject()->setProperty("waitAtCleanup", juce::int64(immediate)); detail.getDynamicObject()->setProperty("exitCodeValid", exitValid);
        detail.getDynamicObject()->setProperty("exitCode", juce::int64(exit)); detail.getDynamicObject()->setProperty("retainedFixturePid", retained(owner.snapshot(), pid));
        detail.getDynamicObject()->setProperty("retainedDescendants", juce::int64(owner.snapshot().retainedDescendants)); nestedEvidence.append(detail);
    }
    {
        const auto session = path("offline session.aura"); session.replaceWithText("{}"); auto root = object(); auto* o = root.getDynamicObject();
        o->setProperty("schema", 1); o->setProperty("sourceId", "aura-deliberately-missing-source-route-owner-test");
        o->setProperty("outputId", "aura-deliberately-missing-dac-route-owner-test"); o->setProperty("outputMode", "exclusive"); o->setProperty("sampleRate", 48000);
        o->setProperty("periodFrames", 256); o->setProperty("workerQuanta", 3); o->setProperty("prefillFrames", 2048);
        o->setProperty("integerDither", false); o->setProperty("session", session.getFullPathName()); o->setProperty("runSeconds", 60);
        check("real AURA CLI launches under desktop ownership", owner.launch(app, config(root), path("real CLI.json"), 12000, 1000));
        Handle child(retain(owner));
        check("real CLI negative preflight returns fault and complete ownership", completed(owner, child.h, 15000)
            && owner.snapshot().phase == RouteProcess::Phase::faulted && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 1 && !owner.snapshot().forced);
        const auto status = owner.snapshot().routeStatus;
        check("real CLI missing endpoints never initialize audio or worker", status["phase"].toString() == "faulted" && status["reason"].toString() == "endpoint-preflight"
            && static_cast<juce::int64>(status["workerPid"]) == 0 && !bool(status["captureEverStarted"]) && !bool(status["renderEverStarted"]));
    }
    DWORD beforeHandles = 0, afterHandles = 0; const bool measured = GetProcessHandleCount(GetCurrentProcess(), &beforeHandles);
    bool repeated = true;
    for (int i = 0; i < 8; ++i)
    {
        RouteProcess repetition; const bool started = repetition.launch(normal, baseConfig, path("repeat.json"), 3000, 1000);
        Handle child(started ? retain(repetition) : nullptr);
        const bool ready = started && active(repetition); repetition.requestStop(); repeated &= ready && completed(repetition, child.h);
    }
    check("eight fresh router lifecycles release owned processes", repeated);
    check("warmed router lifecycle has no parent HANDLE growth", measured && GetProcessHandleCount(GetCurrentProcess(), &afterHandles) && afterHandles == beforeHandles);
    check("all tested exact roots and retained descendants reclaimed", allRecovered);
    auto report = object(); auto* o = report.getDynamicObject(); int failures = 0; juce::Array<juce::var> cases;
    for (const auto& result : results)
    {
        auto item = object(); item.getDynamicObject()->setProperty("name", result.name); item.getDynamicObject()->setProperty("passed", result.passed);
        cases.add(item); failures += !result.passed; std::cout << (result.passed ? "PASS " : "FAIL ") << result.name << '\n';
    }
    o->setProperty("suite", "desktop-owned router process"); o->setProperty("count", int(results.size())); o->setProperty("failed", failures);
    o->setProperty("audioInitialized", false); o->setProperty("allRecovered", allRecovered); o->setProperty("maxPollMilliseconds", juce::int64(maximumPollMs));
    o->setProperty("beforeHandles", juce::int64(beforeHandles)); o->setProperty("afterHandles", juce::int64(afterHandles));
    auto postTerminal = object(); auto* terminal = postTerminal.getDynamicObject();
    terminal->setProperty("forced", postTerminalOutcome.forced); terminal->setProperty("exitCodeValid", postTerminalOutcome.exitCodeValid);
    terminal->setProperty("exitCode", juce::int64(postTerminalOutcome.exitCode)); terminal->setProperty("winError", juce::int64(postTerminalOutcome.winError));
    terminal->setProperty("reason", postTerminalOutcome.reason); terminal->setProperty("cleanupComplete", postTerminalOutcome.cleanupComplete);
    terminal->setProperty("cleanupPending", postTerminalOutcome.cleanupPending); terminal->setProperty("cleanupDeadlineExpired", postTerminalOutcome.cleanupDeadlineExpired);
    terminal->setProperty("cleanupError", juce::int64(postTerminalOutcome.cleanupError)); terminal->setProperty("jobSnapshotsComplete", postTerminalOutcome.jobSnapshotsComplete);
    terminal->setProperty("retainedProcessesExited", postTerminalOutcome.retainedProcessesExited); o->setProperty("postTerminal", postTerminal);
    auto terminalExitReport = object(); auto* exit = terminalExitReport.getDynamicObject();
    exit->setProperty("routePhase", terminalExitOutcome.routeStatus["phase"]); exit->setProperty("routeError", terminalExitOutcome.routeStatus["error"]);
    exit->setProperty("ownerPhase", int(terminalExitOutcome.phase)); exit->setProperty("exitCodeValid", terminalExitOutcome.exitCodeValid);
    exit->setProperty("exitCode", juce::int64(terminalExitOutcome.exitCode)); exit->setProperty("winError", juce::int64(terminalExitOutcome.winError));
    exit->setProperty("reason", terminalExitOutcome.reason); exit->setProperty("cleanupComplete", terminalExitOutcome.cleanupComplete);
    o->setProperty("terminalExit", terminalExitReport);
    auto crashReport = object(); auto* crashed = crashReport.getDynamicObject();
    crashed->setProperty("completed", crashCompleted);
    crashed->setProperty("exactHandleRetained", crashHandleRetained);
    crashed->setProperty("retainError", juce::int64(crashRetainError));
    crashed->setProperty("pid", juce::int64(crashOutcome.processId));
    crashed->setProperty("created", juce::String(crashOutcome.ownerCreated));
    crashed->setProperty("ownerPhase", int(crashOutcome.phase));
    crashed->setProperty("reason", crashOutcome.reason);
    crashed->setProperty("winError", juce::int64(crashOutcome.winError));
    crashed->setProperty("forced", crashOutcome.forced);
    crashed->setProperty("exitCodeValid", crashOutcome.exitCodeValid);
    crashed->setProperty("exitCode", juce::int64(crashOutcome.exitCode));
    crashed->setProperty("cleanupComplete", crashOutcome.cleanupComplete);
    crashed->setProperty("cleanupPending", crashOutcome.cleanupPending);
    crashed->setProperty("cleanupDeadlineExpired", crashOutcome.cleanupDeadlineExpired);
    crashed->setProperty("cleanupError", juce::int64(crashOutcome.cleanupError));
    crashed->setProperty("jobSnapshotsComplete", crashOutcome.jobSnapshotsComplete);
    crashed->setProperty("retainedProcessesExited", crashOutcome.retainedProcessesExited);
    crashed->setProperty("retainedDescendants", juce::int64(crashOutcome.retainedDescendants));
    crashed->setProperty("statusRevision", juce::String(crashOutcome.statusRevision));
    crashed->setProperty("exactRootWait", juce::int64(crashRootWait));
    crashed->setProperty("exactRootExitValid", crashRootExitValid);
    crashed->setProperty("exactRootExit", juce::int64(crashRootExit));
    crashed->setProperty("exactRootError", juce::int64(crashRootError));
    crashed->setProperty("elapsedMilliseconds", juce::int64(crashElapsed));
    o->setProperty("crash259", crashReport);
    o->setProperty("nestedJobs", nestedEvidence); o->setProperty("cases", cases);
    return save(evidence, report) && !failures ? 0 : 1;
}
