#include "transport/SystemRoute.h"
#include "transport/GraphRequest.h"
#include "transport/WorkerControlClient.h"
#include "audio/PluginLibrary.h"
#include "audio/SpectralProcessor.h"
#include "audio/ColorProcessor.h"
#include <cmath>

namespace aura
{
namespace
{
struct GraphReport
{
    juce::Array<juce::var> cases; int failures = 0; bool recovered = true;
    void check(const juce::String& name, bool passed)
    { auto* c = new juce::DynamicObject(); c->setProperty("name", name); c->setProperty("passed", passed); cases.add(juce::var(c)); failures += !passed; }
};
template<class F> bool graphAwait(F predicate, DWORD limit = 10000)
{
    const auto until = GetTickCount64() + limit;
    do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() < until);
    return predicate();
}
uint64_t graphCreated(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(process, &c, &e, &k, &u) ? (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime : 0;
}
bool closeSamples(float value, float expected) { return std::isfinite(value) && std::abs(value - expected) <= 2e-6f; }
struct ShortDiskWrite : NativeGraphStage
{
    static DWORD write(HANDLE h, const char* bytes, DWORD size)
    {
        const auto error = NativeGraphStage::write(h, bytes, size / 2);
        return error ? error : ERROR_DISK_FULL;
    }
};
struct FailingFlush : NativeGraphStage { static DWORD flush(HANDLE) { return ERROR_WRITE_FAULT; } };
struct FailingClose : NativeGraphStage
{ static DWORD close(HANDLE h) { NativeGraphStage::close(h); return ERROR_INVALID_HANDLE; } };
struct FailingPublish : NativeGraphStage
{ static DWORD publish(const juce::File&, const juce::File&) { return ERROR_ACCESS_DENIED; } };
}
// Production owner and render policy, actual isolated DSP children. Capture PCM
// and ReleaseBuffer success/failure are synthetic; no endpoint is activated.
struct GraphRouteIntegrationTests
{
    static bool tick(SystemRoute& route, bool submit = true, float* last = nullptr, bool observeAfter = true,
                     std::vector<float>* trace = nullptr, std::vector<float>* rawTrace = nullptr)
    {
        route.pollGraph(GetTickCount64());
        std::array<std::array<float, transport::frames>, 2> input{}, output{};
        for (auto& c : input) c.fill(.2f);
        const float* in[2]{input[0].data(), input[1].data()}; float* out[2]{output[0].data(), output[1].data()};
        std::array<std::array<float, transport::frames>, 2> raw{};
        float* rawOut[]{raw[0].data(), raw[1].data()};
        uint64_t selected = 0;
        if (!route.backend->syntheticGraphQuantum(in, out, selected, rawTrace ? rawOut : nullptr)) return false;
        route.backend->syntheticGraphSubmission(selected, submit);
        if (last) *last = output[0][255];
        if (trace) trace->insert(trace->end(), output[0].begin(), output[0].end());
        if (rawTrace) rawTrace->insert(rawTrace->end(), raw[0].begin(), raw[0].end());
        for (auto* worker : {&route.worker, &route.alternate})
            if (auto* channel = worker->channel())
            {
                const auto target = transport::acquire(channel->input.write);
                if (transport::acquire(channel->ready) == 1 && !graphAwait([&]
                    { return transport::acquire(channel->output.write) >= target || transport::acquire(channel->ready) != 1; }, 2000)) return false;
            }
        if (observeAfter) { route.pollGraph(GetTickCount64()); route.process = route.activeWorker().poll(); }
        return true;
    }
    static bool start(SystemRoute& route, const juce::File& exe, const juce::File& session, const juce::File& directory)
    {
        route.routeDirectory = directory; route.ownExecutable = exe; route.ownerCreated = graphCreated(GetCurrentProcess());
        route.configuration.audio.outputRate = 48000; route.configuration.audio.workerQuanta = 3;
        route.configuration.session = session; route.configuration.runSeconds = 60;
        route.sessionSnapshot = directory.getChildFile("worker-session.aura");
        if (!route.worker.launch(exe.getFullPathName().toWideCharPointer(), session.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, route.sessionSnapshot.getFullPathName().toWideCharPointer())) return false;
        if (!graphAwait([&] { return route.worker.poll().phase != transport::WorkerProcess::Phase::starting; })
            || route.worker.snapshot().phase != transport::WorkerProcess::Phase::ready) return false;
        route.process = route.worker.snapshot(); route.backend = std::make_unique<WasapiBackend>();
        route.phase = SystemRoute::Phase::running;
        return route.backend->prepareSyntheticGraph(route.configuration.audio, *route.worker.channel());
    }
    static void run(GraphReport& report, const juce::File& exe, const juce::File& oldSession,
                    const std::vector<juce::File>& candidates, const juce::File& dir)
    {
        SystemRoute route; const bool initialized = start(route, exe, oldSession, dir);
        uint64_t deadline = 0;
        report.check("deadline includes full accepted coverage plus queue fade silence with upward rounding",
            graphWarmupDeadline(1000, 48000, 3, 8959, 0, 256, deadline) && deadline == 13235);
        report.check("zero history still consumes one complete candidate output", graphWarmupDeadline(1000, 48000, 3, 0, 0, 0, deadline) && deadline == 13043);
        report.check("deadline rejects launch tick overflow", !graphWarmupDeadline(UINT64_MAX, 48000, 3, 8959, 0, 256, deadline));
        report.check("deadline rejects history below PDC and excessive mixed coverage", !graphWarmupDeadline(0,48000,3,255,0,256,deadline)
            && !graphWarmupDeadline(0,48000,3,transport::maximumWarmupCoverage+1,0,256,deadline));
        report.check("deadline rejects unsupported rate and queue depth", !graphWarmupDeadline(0,12345,3,0,0,0,deadline)
            && !graphWarmupDeadline(0,48000,0,0,0,0,deadline) && !graphWarmupDeadline(0,48000,transport::maximumReservedQuanta+1,0,0,0,deadline));
        report.check("actual old graph child and production backend policy prepare without hardware", initialized);
        if (!initialized) return;
        auto fixedRequest = route.configuration.audio;
        fixedRequest.highQualitySrc = true;
        report.check("output-rate-only synthetic source explicitly rejects fixed high-quality capture conversion",
            !route.backend->prepareSyntheticGraph(fixedRequest, *route.worker.channel()));
        float last = 0; bool exact = true;
        std::vector<float> startupTrace, startupRaw;
        for (int i = 0; i < 20; ++i) exact &= tick(route, true, &last, true, &startupTrace, &startupRaw);
        report.check("old actual DSP child returns stable unity audio through SRC and deadline policy", exact && closeSamples(last, .2f));
        float startupStep = 0, rawStep = 0, windowError = 0;
        size_t firstRaw = startupRaw.size();
        for (size_t n = 0; n < startupRaw.size(); ++n)
            if (startupRaw[n] != 0) { firstRaw = n; break; }
        // Independent oracle from the same worker's PCM before the output fade.
        // A legitimate SRC waveform step is not a universal click threshold.
        constexpr size_t fadeFrames = 480; // 10 ms at this route's 48 kHz.
        bool windowExact = startupTrace.size() == startupRaw.size()
            && firstRaw + fadeFrames < startupTrace.size();
        for (size_t n = 0; n < startupTrace.size() && n < startupRaw.size(); ++n)
        {
            const float gain = n < firstRaw ? 0.0f
                : n - firstRaw >= fadeFrames ? 1.0f : float(n - firstRaw) / float(fadeFrames - 1);
            const float expected = startupRaw[n] * gain;
            windowError = std::max(windowError, std::abs(startupTrace[n] - expected));
            windowExact &= startupTrace[n] == expected;
        }
        for (size_t n = 1; n < startupTrace.size(); ++n)
        {
            startupStep = std::max(startupStep, std::abs(startupTrace[n] - startupTrace[n - 1]));
            if (n < startupRaw.size()) rawStep = std::max(rawStep, std::abs(startupRaw[n] - startupRaw[n - 1]));
        }
        report.check("actual isolated worker SRC output equals independent 10 ms PCM window then exact steady PCM",
            exact && windowExact && !startupTrace.empty() && startupTrace.front() == 0 && closeSamples(startupTrace.back(), .2f));
        auto* startupEvidence = new juce::DynamicObject();
        startupEvidence->setProperty("maxStep", startupStep); startupEvidence->setProperty("rawMaxStep", rawStep);
        startupEvidence->setProperty("firstRawSample", static_cast<int>(firstRaw));
        startupEvidence->setProperty("fadeFrames", static_cast<int>(fadeFrames));
        startupEvidence->setProperty("maxWindowError", windowError);
        startupEvidence->setProperty("allTicksSucceeded", exact);
        juce::Array<juce::var> startupSamples; for (float sample : startupTrace) startupSamples.add(sample);
        startupEvidence->setProperty("samples", juce::var(startupSamples));
        juce::Array<juce::var> rawSamples; for (float sample : startupRaw) rawSamples.add(sample);
        startupEvidence->setProperty("rawSamples", juce::var(rawSamples));
        dir.getChildFile("startup-trace.json").replaceWithText(juce::JSON::toString(juce::var(startupEvidence)));
        WorkerControlClient client;
        auto connect = [&]
        {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, route.activeWorker().snapshot().processId);
            bool member = false;
            const bool ok = h && route.activeWorker().queryJobMembership(h, member) == 0 && member
                && client.attachVerified(route.activeWorker().mappingName() + L"-Control", GetCurrentProcessId(), route.activeWorker().snapshot().processId, h);
            if (h) CloseHandle(h);
            return ok;
        };
        report.check("old worker controller uses exact child identity and job membership", connect());
        uint64_t n = 1;
        report.check("partial write on a full disk never publishes a route request", stageGraphRequest<ShortDiskWrite>(candidates.front(), dir, n,
            GetCurrentProcessId(), route.ownerCreated) == ERROR_DISK_FULL && !graphRequestFile(dir, n).exists());
        report.check("full Write followed by flush failure never publishes a request", stageGraphRequest<FailingFlush>(candidates.front(), dir, n,
            GetCurrentProcessId(), route.ownerCreated) == ERROR_WRITE_FAULT && !graphRequestFile(dir, n).exists());
        route.pollGraph(GetTickCount64());
        report.check("failed flush keeps old graph generation and worker", route.graphSequence == 0 && !route.graphPending && client.connected());
        report.check("close failure preserves only ignored pending evidence", stageGraphRequest<FailingClose>(candidates.front(), dir, n,
            GetCurrentProcessId(), route.ownerCreated) == ERROR_INVALID_HANDLE && !graphRequestFile(dir, n).exists());
        report.check("publish failure preserves only ignored pending evidence", stageGraphRequest<FailingPublish>(candidates.front(), dir, n,
            GetCurrentProcessId(), route.ownerCreated) == ERROR_ACCESS_DENIED && !graphRequestFile(dir, n).exists());
        // File sharing prevents a partially written request becoming a rejection.
        const auto busyFile = graphRequestFile(dir, n);
        HANDLE held = CreateFileW(busyFile.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        const auto old = route.activeWorker().snapshot().processId;
        route.pollGraph(GetTickCount64());
        report.check("open exclusive producer is retried without consuming its sequence", held != INVALID_HANDLE_VALUE && route.graphSequence == 0 && !route.graphPending);
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        route.pollGraph(GetTickCount64());
        report.check("closed empty request is rejected and current worker remains controlled", route.graphSequence == n && route.graphPhase == "rejected"
            && route.activeWorker().snapshot().processId == old && client.connected());
        ++n;
        report.check("wrong root identity stages only a bounded file", stageGraphRequest(candidates.front(), dir, n, GetCurrentProcessId(), route.ownerCreated + 1) == 0);
        route.pollGraph(GetTickCount64());
        report.check("wrong root creation rejects before starting a candidate", route.graphSequence == n && route.graphError == ERROR_INVALID_DATA
            && route.graphCleanupComplete && !route.graphPending && route.activeWorker().snapshot().processId == old);
        ++n;
        juce::var wrongCapability;
        const auto incompatibleFile = graphRequestFile(dir, n);
        bool incompatibleStaged = stageGraphRequest(candidates.front(), dir, n, GetCurrentProcessId(), route.ownerCreated) == 0
            && readGraphFile(incompatibleFile, wrongCapability) == 0;
        if (incompatibleStaged) {
            wrongCapability["graphRequest"].getDynamicObject()->setProperty("handoffCapability", "aura-warmup-v4");
            incompatibleStaged = incompatibleFile.replaceWithText(juce::JSON::toString(wrongCapability));
        }
        report.check("closed wrong capability envelope preserves valid owner identity", incompatibleStaged);
        route.pollGraph(GetTickCount64());
        report.check("wrong capability rejects before candidate launch or generation directory", incompatibleStaged && route.graphSequence == n
            && route.graphError == ERROR_INVALID_DATA && !route.graphPending && !route.graphNewPid && route.graphCleanupComplete
            && route.activeWorker().snapshot().processId == old
            && !dir.getChildFile("worker-generation-"+juce::String(std::to_string(n))).exists());
        ++n;
        report.check("expired first offer fixture stages a real candidate", stageGraphRequest(candidates.front(), dir, n, GetCurrentProcessId(), route.ownerCreated) == 0);
        // Construct this control-owner fixture without calling pollGraph before
        // aging launchTime; an immediately ready child must not race the setup.
        const bool expiredLaunched = route.otherWorker().launch(exe.getFullPathName().toWideCharPointer(),
            graphRequestFile(dir,n).getFullPathName().toWideCharPointer(), transport::WorkerProcess::Kind::graph, 10000);
        route.graphSequence = n; route.graphPending = expiredLaunched; route.graphOffered = route.graphCommitted = false;
        route.graphCleanupComplete = !expiredLaunched; route.graphDeadline = 0; route.graphPhase = "loading";
        const bool expiredCandidateReady = expiredLaunched
            && graphAwait([&] { return route.otherWorker().poll().phase != transport::WorkerProcess::Phase::starting; })
            && route.otherWorker().snapshot().phase == transport::WorkerProcess::Phase::ready;
        const auto expiredPid = route.otherWorker().snapshot().processId;
        route.graphNewPid = expiredPid;
        const auto latestTick = GetTickCount64();
        if (expiredCandidateReady && latestTick >= 20000) route.graphStarted = latestTick - 20000;
        // Feed the earlier captured caller tick: only the refreshed check before
        // offer can prevent publication of this valid but expired candidate.
        route.pollGraph(route.graphStarted);
        report.check("expired ready candidate never reaches render despite stale caller tick", expiredCandidateReady && latestTick >= 20000
            && expiredPid && expiredPid != old && !route.graphOffered && !route.graphPending && !route.graphCommitted
            && route.graphError == ERROR_TIMEOUT && route.graphPhase == "rejected" && route.graphCleanupComplete
            && route.backend->graphStatus().phase == transport::GraphHandoff::Phase::idle
            && route.activeWorker().snapshot().processId == old && client.connected());
        ++n;
        const auto firstPanel = dir.getSiblingFile("spectral-short.aura");
        report.check("a real single-effect candidate with an editor hint stages before cancellation",
            stageGraphRequest(firstPanel, dir, n, GetCurrentProcessId(), route.ownerCreated, true) == 0
            && juce::JSON::parse(graphRequestFile(dir, n))["graphRequest"]["prepareFirstEditor"] == juce::var(true));
        bool offered = false;
        for (int i = 0; i < 2000 && !offered; ++i)
        { exact &= tick(route); offered = route.graphOffered; Sleep(1); }
        report.check("candidate cancellation targets a real separately prepared process", offered && route.graphNewPid && route.graphNewPid != old);
        if (offered) route.backend->cancelGraph(ERROR_CANCELLED);
        for (int i = 0; i < 40 && route.graphPending; ++i) exact &= tick(route);
        report.check("cancel waits render detach and exact cleanup while retaining old client", !route.graphPending && route.graphPhase == "rejected"
            && !route.graphCommitted && route.graphCleanupComplete && route.activeWorker().snapshot().processId == old && client.connected());
        const auto cancelled = juce::JSON::parse(route.candidateSnapshot);
        report.check("detached rejected candidate stops normally and never saves the editor hint",
            cancelled.isObject() && !cancelled.hasProperty("graphRequest") && !route.otherWorker().snapshot().forced);
        const auto retiredCleanly = [&](const juce::File& previous)
        {
            const auto& owner = route.otherWorker().snapshot();
            return route.graphRetiredPid && route.graphRetiredPid == owner.processId
                && owner.cleanupComplete && owner.exitCodeValid && !owner.exitCode && !owner.winError
                && !owner.forced && !route.graphRetiredForced && previous != route.sessionSnapshot
                && previous.existsAsFile() && previous.getSize() == 0;
        };
        ++n;
        for (const auto& candidate : candidates)
        {
            const auto previousPid = route.activeWorker().snapshot().processId;
            const auto previousSnapshot = route.sessionSnapshot;
            const auto bytesBefore = candidate.loadFileAsString();
            ProcessGraph reference; PluginLibrary library;
            const bool referencePrepared = reference.loadSession(juce::JSON::parse(bytesBefore), library).isEmpty()
                && reference.prepare(48000, 256).isEmpty();
            const int expectedLatency = reference.pdcLatency;
            const auto expectedHistory = reference.preparedInputHistory();
            report.check("candidate reference graph prepares before actual worker handoff", referencePrepared);
            reference.release();
            report.check("only the explicit single-effect handoff gets the display hint",
                stageGraphRequest(candidate, dir, n, GetCurrentProcessId(), route.ownerCreated, candidate == firstPanel) == 0
                && juce::JSON::parse(graphRequestFile(dir, n))["graphRequest"].hasProperty("prepareFirstEditor") == (candidate == firstPanel));
            bool generated = false;
            bool activeOnlyControl = true, immutableDeadline = true;
            uint64_t frozenDeadline = 0;
            for (int i = 0; i < 4000 && !generated; ++i)
            {
                exact &= tick(route, false);
                if (!route.graphCommitted) {
                    const auto status = route.status();
                    activeOnlyControl &= static_cast<juce::int64>(status["workerPid"]) == previousPid
                        && status["workerControl"].toString() == juce::String((route.activeWorker().mappingName()+L"-Control").c_str());
                }
                if (route.graphDeadline) {
                    if (!frozenDeadline) frozenDeadline = route.graphDeadline;
                    else immutableDeadline &= route.graphDeadline == frozenDeadline;
                }
                generated = route.handoff.phase == transport::GraphHandoff::Phase::completed;
                Sleep(1);
            }
            report.check("candidate real processed output warms and commits while active mapping changes", generated && route.graphCommitted
                && route.handoff.acceptedCandidate > 0 && route.handoff.firstSequence > 1 && route.handoff.commitSequence > route.handoff.firstSequence
                && route.graphRetiredPid == previousPid && route.activeWorker().snapshot().processId == route.graphNewPid);
            report.check("actual candidate worker acknowledges graph latency", referencePrepared && generated
                && route.activeWorker().snapshot().latencyFrames == uint32_t(expectedLatency));
            report.check("actual candidate worker preserves complete prepared history acknowledgement", generated && referencePrepared
                && route.activeWorker().snapshot().historySamples == expectedHistory.samples
                && route.activeWorker().snapshot().warmupCoverageSamples == expectedHistory.warmupCoverageSamples
                && route.activeWorker().snapshot().historyKind == (expectedHistory.kind == PreparedInputHistory::Kind::finite
                    ? transport::HistoryKind::finite : transport::HistoryKind::unknown));
            report.check("warm candidate has no normal status control target and deadline never slides", generated && activeOnlyControl && frozenDeadline && immutableDeadline);
            report.check("generated PCM alone cannot publish completed route handoff", generated && route.graphPending && route.graphPhase == "submission-pending"
                && route.graphCleanupComplete && route.backend->graphSubmittedRequest() != n);
            report.check("only the superseded worker retires without a stopped save", retiredCleanly(previousSnapshot));
            route.backend->syntheticGraphSubmission(n, false); route.pollGraph(GetTickCount64());
            report.check("failed simulated Release cannot approve new graph", route.graphPending && route.graphPhase == "submission-pending");
            // Equivalent owner/RT race: a timeout intent based on an earlier
            // observation loses to an actual commit. It cannot stain success.
            route.graphError = ERROR_TIMEOUT; route.backend->cancelGraph(ERROR_TIMEOUT);
            exact &= tick(route, true);
            report.check("successful simulated new-generation submission completes owner receipt", !route.graphPending && route.graphPhase == "completed"
                && !route.graphError && route.backend->graphSubmittedRequest() == n && route.workerGeneration == n);
            client.close(); report.check("explicit committed identity switch attaches new exact worker", connect());
            for (int i = 0; i < 12; ++i) exact &= tick(route, true, &last);
            report.check("actual new graph produces expected stable samples after transition", closeSamples(last, .1f));
            report.check("candidate input was never overwritten", candidate.loadFileAsString() == bytesBefore);
            const bool current = graphAwait([&] { client.poll(); return client.current(); }, 2000);
            report.check("new control attachment receives actual telemetry before accepting save", current);
            const bool saved = current && client.requestSave();
            for (int i = 0; i < 100 && client.savePending(); ++i) { exact &= tick(route); client.poll(); Sleep(1); }
            const auto receipt = client.saveResult();
            const auto directory = dir.getChildFile("worker-generation-" + juce::String(std::to_string(n)));
            report.check("new worker live sequence1 saves in its distinct generation directory", saved && receipt.phase == WorkerControlClient::SavePhase::succeeded
                && receipt.sequence == 1 && readLiveSessionReceipt(liveSessionFile(directory, receipt.sequence), receipt.sequence, receipt.workerPid, receipt.workerCreated));
            if (candidate.getFileName().startsWith("spectral") || candidate.getFileName().startsWith("color-"))
            {
                const auto liveDocument = juce::JSON::parse(liveSessionFile(directory, receipt.sequence));
                ProcessGraph recalled;
                report.check("actual builtin worker live state restores with measured PDC and exact control bytes " + candidate.getFileName(),
                    !liveDocument.hasProperty("graphRequest") && recalled.loadSession(liveDocument, library).isEmpty() && !recalled.hasMissing()
                    && recalled.prepare(48000, 256).isEmpty() && recalled.pdcLatency == expectedLatency
                    && liveDocument["lanes"][0]["slots"][0]["state"].toString()
                        == juce::JSON::parse(bytesBefore)["lanes"][0]["slots"][0]["state"].toString());
                recalled.release();
            }
            ++n;
        }
        report.check("all continuous synthetic callbacks remained healthy", exact);
        client.close();
        report.check("stop-race candidate stages with first-editor preparation",
            stageGraphRequest(firstPanel, dir, n, GetCurrentProcessId(), route.ownerCreated, true) == 0);
        const auto lastSnapshot = route.sessionSnapshot;
        bool committedBeforeObservation = false;
        for (int i = 0; i < 4000 && !committedBeforeObservation; ++i)
        {
            exact &= tick(route, true, nullptr, false);
            committedBeforeObservation = route.backend->graphStatus().committed && route.backend->graphStatus().request == n;
            Sleep(1);
        }
        report.check("actual render commit can precede control owner observation", committedBeforeObservation && !route.graphCommitted && route.workerGeneration == n - 1);
        route.finish();
        const auto stopped = juce::JSON::parse(route.sessionSnapshot);
        report.check("stop racing a committed handoff releases only the old reservation", retiredCleanly(lastSnapshot)
            && !route.activeWorker().snapshot().forced && stopped.isObject() && !stopped.hasProperty("graphRequest"));
        report.recovered &= route.worker.snapshot().cleanupComplete && route.alternate.snapshot().cleanupComplete;
        report.check("stop adopts only current generation snapshot after both actual child cleanups", route.terminal() && route.exitCode() == 0
            && route.sessionSnapshotSaved && route.workerGeneration == n
            && route.sessionSnapshot.getParentDirectory().getFileName() == "worker-generation-" + juce::String(std::to_string(n))
            && report.recovered);
        report.check("synthetic owner never claims actual physical starts", !bool(route.status()["captureEverStarted"]) && !bool(route.status()["renderEverStarted"]));
    }
};
juce::var runGraphRouteIntegrationTests(const juce::File& executable, const juce::File& evidence)
{
    GraphReport report;
    uint64_t number = 0;
    report.check("graph identifiers retain full unsigned range", graphSequence(juce::String("18446744073709551615"), number) && number == UINT64_MAX);
    report.check("graph identifiers reject overflow and leading zeros", !graphSequence(juce::String("18446744073709551616"), number)
        && !graphSequence(juce::String("01"), number) && !graphSequence(juce::var(1), number));
    const auto directory = evidence.getChildFile("graph-route-" + juce::Uuid().toString()); directory.createDirectory();
    ProcessGraph base; base.protection = false; juce::String error;
    const auto original = directory.getChildFile("old.aura");
    report.check("base old session comes from actual ProcessGraph producer", original.replaceWithText(juce::JSON::toString(base.session(&error))) && error.isEmpty());
    ProcessGraph reduced; reduced.protection = false; reduced.lanes[0]->gainDb = -6.020599913f;
    const auto gain = directory.getChildFile("gain.aura");
    report.check("candidate graph changes actual mixing state", gain.replaceWithText(juce::JSON::toString(reduced.session(&error))) && error.isEmpty());
    std::vector<juce::File> candidates{gain};
    PluginLibrary builtinLibrary;
    for (const char* id : {"spectral-resonance", "spectral-resonance-short"})
    {
    ProcessGraph spectralGraph; spectralGraph.protection = false;
    spectralGraph.lanes[0]->gainDb = -6.020599913f;
    auto spectralInsert = builtinLibrary.builtin(id);
    auto* spectral = dynamic_cast<SpectralProcessor*>(spectralInsert->processor.get());
    const bool configured = spectral && spectral->setParameterPlain("depth", 0)
        && spectral->setParameterPlain("maxCut", 5) && spectral->setParameterPlain("highHz", 9000)
        && spectral->setParameterPlain("frequencyBias", 3);
    spectralGraph.lanes[0]->slots.push_back(std::move(spectralInsert));
    const auto spectralFile = directory.getChildFile(juce::String(id) == "spectral-resonance" ? "spectral.aura" : "spectral-short.aura");
    error.clear(); const auto spectralDocument = spectralGraph.session(&error);
    const bool spectralSaved = configured && error.isEmpty()
        && spectralFile.replaceWithText(juce::JSON::toString(spectralDocument));
    report.check("builtin spectral candidate uses actual nondefault state producer " + juce::String(id), spectralSaved);
    if (spectralSaved && juce::String(id) == "spectral-resonance-short")
    {
        report.check("short-window actual graph prepares with independently expected 1024 sample PDC",
            spectralGraph.prepare(48000, 256).isEmpty() && spectralGraph.pdcLatency == 1024);
        spectralGraph.release();
    }
    if (spectralSaved) candidates.push_back(spectralFile);
    }
    for (int factor : {4, 8})
    {
        ProcessGraph graph; graph.protection = false; graph.lanes[0]->gainDb = -6.020599913f;
        auto insert = builtinLibrary.builtin("harmonic-color-" + juce::String(factor) + "x");
        auto* color = dynamic_cast<ColorProcessor*>(insert->processor.get());
        const bool controls = color && color->setParameterPlain("drive", 12) && color->setParameterPlain("bias", .25f)
            && color->setParameterPlain("mix", 0);
        graph.lanes[0]->slots.push_back(std::move(insert));
        const auto file = directory.getChildFile("color-" + juce::String(factor) + ".aura");
        error.clear(); const auto document = graph.session(&error);
        const bool written = controls && error.isEmpty() && file.replaceWithText(juce::JSON::toString(document));
        report.check("color handoff candidate uses actual nondefault state producer " + juce::String(factor), written);
        if (written) candidates.push_back(file);
    }
#if AURA_CONTROL_FORMAT_FIXTURES
    // The app may be staged outside the build tree to preserve an open UI.
    // Resolve fixture ownership from its existing compiled target path instead
    // of guessing it from the executable's current parent directories.
    const auto build = juce::File(AURA_CLAP_FIXTURE_PATH).getParentDirectory().getParentDirectory();
    const std::array<juce::File, 3> fixtures{build.getChildFile("AuraProbe_artefacts/Release/VST3/Aura Probe.vst3"),
        build.getChildFile("AuraProbe_artefacts/Release/LV2/Aura Probe.lv2"), build.getChildFile("Release/AuraClapProbe.clap")};
    for (size_t f = 0; f < fixtures.size(); ++f)
    {
        ProcessGraph graph; graph.protection = false; PluginLibrary library; bool loaded = false;
        for (const auto& description : library.scan(fixtures[f]))
        {
            if (description.name.contains("Mono")) continue;
            auto slot = library.create(description, 48000, 256, fixtures[f].getFullPathName());
            if (slot && slot->processor) { graph.lanes[0]->slots.push_back(std::move(slot)); loaded = true; break; }
        }
        const auto file = directory.getChildFile("format-" + juce::String(int(f)) + ".aura");
        const auto routeError = loaded ? graph.setRoutingConnections(graph.routingConnections()) : juce::String("Plugin not loaded.");
        error.clear(); const auto state = graph.session(&error);
        report.check("native schema3 patch candidate state producer format " + juce::String(int(f)), loaded && routeError.isEmpty()
            && int(state["schema"]) == 3 && error.isEmpty() && file.replaceWithText(juce::JSON::toString(state)));
        if (loaded) candidates.push_back(file);
    }
#endif
    const auto routeDirectory = directory.getChildFile("owned-route"); routeDirectory.createDirectory();
    GraphRouteIntegrationTests::run(report, executable, original, candidates, routeDirectory);
    auto* root = new juce::DynamicObject(); root->setProperty("count", report.cases.size()); root->setProperty("failed", report.failures);
    root->setProperty("cases", juce::var(report.cases)); root->setProperty("allRecovered", report.recovered);
    root->setProperty("hardwareStreamsStarted", false); root->setProperty("submissionIsSynthetic", true);
    return juce::var(root);
}
}
