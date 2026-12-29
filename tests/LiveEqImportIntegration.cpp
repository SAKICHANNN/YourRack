#include "ui/SystemControlView.h"
#include "ui/EqTextPastePanel.h"
#include "ui/GraphicEqEditor.h"
#include "transport/GraphRequest.h"
#include "transport/LiveSessionReceipt.h"
#include "session/SessionSchema.h"
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace aura
{
juce::var runLiveEqImportIntegration(SystemControlView& view, const juce::File& evidence)
{
    auto* report = new juce::DynamicObject(); juce::var result(report);
    report->setProperty("passed", false);
    report->setProperty("scope", "Actual file callback and own Curve EQ export pasted without a manual phase change, two live worker handoffs and three finite input tones. Energy is submitted float PCM after successful encode/ReleaseBuffer, not post-codec bytes, DAC fidelity or uninterrupted music.");
    report->setProperty("absoluteToleranceDb", .5);
    report->setProperty("relativeToleranceDb", .5);
    juce::Array<juce::var> cases, stages, identities, handoffs;
    bool okay = true, safetyFailed = false;
    const auto check = [&](const char* name, bool passed) {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        cases.add(juce::var(row)); okay &= passed; return passed;
    };
    const auto ownerPid = view.observed.processId;
    const auto ownerCreated = view.observed.ownerCreated;
    const auto directory = view.routeDirectory;
    const auto original = view.session;
    const bool verifyExistingInputRestart = view.processingOnlyRestartWiring.has_value();
    const auto originalTime = original.getLastModificationTime();
    juce::MemoryBlock originalBytes;
    const bool originalRead = original.loadFileAsData(originalBytes);
    const auto originalDocument = juce::JSON::parse(original);
    const bool protection = bool(originalDocument["protection"]);
    report->setProperty("routePid", juce::int64(ownerPid));
    report->setProperty("routeCreated", juce::String(std::to_string(ownerCreated)));
    report->setProperty("routeDirectory", directory.getFullPathName());
    report->setProperty("originalSession", original.getFullPathName());

    struct HeldWorker
    {
        HANDLE handle = nullptr; DWORD pid = 0; uint64_t created = 0;
        ~HeldWorker() { if (handle) CloseHandle(handle); }
    };
    std::vector<std::unique_ptr<HeldWorker>> workers;
    const auto retainCurrent = [&]() -> HeldWorker* {
        const auto pid = view.controls.attachedPid(); const auto created = view.controls.attachedCreated();
        for (const auto& held : workers) if (held->pid == pid && held->created == created) return held.get();
        auto held = std::make_unique<HeldWorker>(); held->handle = view.controls.retainAttachedWorker();
        FILETIME c{}, e{}, k{}, u{};
        if (!held->handle || GetProcessId(held->handle) != pid || !GetProcessTimes(held->handle, &c, &e, &k, &u)
            || ((uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime) != created) return nullptr;
        held->pid = pid; held->created = created;
        auto* row = new juce::DynamicObject(); row->setProperty("pid", juce::int64(pid));
        row->setProperty("created", juce::String(std::to_string(created))); row->setProperty("originalHandle", true);
        identities.add(juce::var(row)); workers.push_back(std::move(held)); return workers.back().get();
    };
    const auto exitedZero = [](const HeldWorker& held) {
        DWORD code = STILL_ACTIVE;
        return held.handle && WaitForSingleObject(held.handle, 0) == WAIT_OBJECT_0
            && GetExitCodeProcess(held.handle, &code) && code == 0;
    };
    const auto necessaryErrorsZero = [](const juce::var& status) {
        for (const auto* key : {"error", "statusError", "graphError", "workerError", "captureError", "renderError",
                               "externalFault", "deadlineMisses", "lateDropped", "conversionFailures", "outputClippedSamples"}) {
            const auto value = status[key];
            if ((!value.isInt() && !value.isInt64()) || juce::int64(value) != 0) return false;
        }
        return true;
    };
    const auto ownerCurrent = [&] {
        return !safetyFailed && view.observed.processId == ownerPid && view.observed.ownerCreated == ownerCreated
            && view.routeDirectory == directory && view.audioRunning() && !view.observed.forced
            && !view.observed.cleanupComplete && necessaryErrorsZero(view.observed.routeStatus);
    };
    const auto listeningState = [&](const juce::var& document) {
        const auto gain = document["master"]["gainDb"];
        return session::shape(document) && (gain.isDouble() || gain.isInt() || gain.isInt64())
            && std::abs(double(document["master"]["gainDb"]) + 36.) < 1e-4
            && document["protection"].isBool() && bool(document["protection"]) == protection;
    };

    // Observe the production Save result before a completed handoff rebinds
    // controls and clears the old client's SaveResult. No Mapping is fabricated.
    HeldWorker* captureWorker = nullptr;
    juce::File captureDirectory, capturedFile;
    WorkerControlClient::SaveResult capturedSave;
    bool capturedValid = false;
    const auto observeCapture = [&] {
        if (!captureWorker || capturedValid) return;
        const auto& saved = view.controls.saveResult();
        if (saved.phase != WorkerControlClient::SavePhase::succeeded || saved.workerPid != captureWorker->pid
            || saved.workerCreated != captureWorker->created) return;
        const auto file = liveSessionFile(captureDirectory, saved.sequence);
        if (readLiveSessionReceipt(file, saved.sequence, saved.workerPid, saved.workerCreated)
            && listeningState(juce::JSON::parse(file)))
        { capturedSave = saved; capturedFile = file; capturedValid = true; }
    };
    const auto tick = [&] {
        observeCapture(); view.timerCallback(); observeCapture();
        const auto& status = view.observed.routeStatus;
        if (!safetyFailed && bool(status["renderPeakObserved"])) {
            const auto value = status["renderSamplePeak"];
            const double peak = double(value);
            if ((!value.isDouble() && !value.isInt() && !value.isInt64()) || !std::isfinite(peak) || peak > .001) {
                safetyFailed = true; report->setProperty("safetyRejection", status.clone()); view.requestClose();
            }
        }
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) { PostQuitMessage(int(message.wParam)); break; }
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        observeCapture(); Sleep(2);
    };
    const auto wait = [&](const std::function<bool()>& done, DWORD milliseconds = 8000) {
        const auto deadline = GetTickCount64() + milliseconds;
        while (!done() && GetTickCount64() < deadline) tick();
        return done();
    };

    struct Energy
    {
        double capture = 0, render = 0;
        juce::int64 revision = 0, inputFrames = 0, outputFrames = 0;
        uint32_t fresh = 0; uint64_t stableMs = 0;
    };
    const auto energy = [&](Energy& value) {
        const auto& status = view.observed.routeStatus;
        for (const auto* key : {"revision", "srcFramesRendered", "dspFramesSubmitted"})
            if (!status[key].isInt() && !status[key].isInt64()) return false;
        for (const auto* key : {"captureSignalEnergy", "renderSignalEnergy"})
            if (!status[key].isDouble() && !status[key].isInt() && !status[key].isInt64()) return false;
        value.capture = double(status["captureSignalEnergy"]); value.render = double(status["renderSignalEnergy"]);
        value.revision = juce::int64(status["revision"]);
        value.inputFrames = juce::int64(status["srcFramesRendered"]);
        value.outputFrames = juce::int64(status["dspFramesSubmitted"]);
        return ownerCurrent() && view.controls.current() && value.revision > 0
            && value.inputFrames >= 0 && value.outputFrames >= 0
            && std::isfinite(value.capture) && std::isfinite(value.render) && value.capture >= 0 && value.render >= 0;
    };
    const auto energyJson = [](const Energy& value) {
        auto* row = new juce::DynamicObject(); row->setProperty("captureEnergy", value.capture);
        row->setProperty("renderEnergy", value.render); row->setProperty("revision", value.revision);
        row->setProperty("srcFramesRendered", value.inputFrames); row->setProperty("dspFramesSubmitted", value.outputFrames);
        row->setProperty("freshRevisions", int(value.fresh)); row->setProperty("stableMs", juce::int64(value.stableMs));
        return juce::var(row);
    };
    const auto quiet = [&](Energy& value, ULONGLONG deadline) {
        Energy previous, first;
        if (!energy(previous)) return false;
        first = previous; auto stableSince = GetTickCount64(); uint32_t fresh = 0;
        while (GetTickCount64() < deadline) {
            tick(); Energy now;
            if (!energy(now) || now.revision < previous.revision || now.capture < previous.capture || now.render < previous.render
                || now.inputFrames < previous.inputFrames || now.outputFrames < previous.outputFrames) return false;
            if (now.revision == previous.revision) continue;
            ++fresh;
            if (now.capture != previous.capture || now.render != previous.render) { stableSince = GetTickCount64(); fresh = 1; first = now; }
            now.stableMs = GetTickCount64() - stableSince; now.fresh = fresh;
            if (now.stableMs >= 1000 && fresh >= 4 && now.inputFrames > first.inputFrames && now.outputFrames > first.outputFrames)
            { value = now; return true; }
            previous = now;
        }
        return false;
    };
    double baselineGain = 0;
    const auto toneStage = [&](const char* name, double absolute, double relative) {
        auto* row = new juce::DynamicObject(); juce::var stage(row); stages.add(stage);
        row->setProperty("name", name); row->setProperty("expectedAbsoluteDb", absolute); row->setProperty("expectedRelativeDb", relative);
        row->setProperty("passed", false);
        const auto deadline = GetTickCount64() + 8000;
        Energy before, after;
        if (!quiet(before, deadline)) { row->setProperty("error", "No fresh stable pre-tone energy within stage deadline"); return false; }
        row->setProperty("before", energyJson(before));
        row->setProperty("beforeRoute", view.observed.routeStatus.clone());
        if (view.inputTest.active() || !view.inputTestBinding().isNotEmpty()) { row->setProperty("error", "Input source unavailable"); return false; }
        view.toggleInputTest(); row->setProperty("sourceStarted", view.inputTest.active());
        if (!view.inputTest.active()) { row->setProperty("error", "Fixed source did not start"); return false; }
        while (view.inputTest.active() && GetTickCount64() < deadline && ownerCurrent()) tick();
        const auto source = view.inputTestObserved;
        row->setProperty("sourcePid", juce::int64(source.processId)); row->setProperty("sourceExit", juce::int64(source.exitCode));
        row->setProperty("sourceFinished", source.finished); row->setProperty("sourceCancelled", source.cancelled);
        if (view.inputTest.active() || !source.finished || source.cancelled || !source.exitCodeValid || source.exitCode || !ownerCurrent())
        { row->setProperty("error", "Fixed source did not complete naturally on the original route"); return false; }
        if (!quiet(after, deadline)) { row->setProperty("error", "No fresh stable post-tone energy within stage deadline"); return false; }
        row->setProperty("after", energyJson(after));
        row->setProperty("afterRoute", view.observed.routeStatus.clone());
        const double captured = after.capture - before.capture, rendered = after.render - before.render;
        row->setProperty("captureEnergyDelta", captured); row->setProperty("renderEnergyDelta", rendered);
        if (!(std::isfinite(captured) && std::isfinite(rendered) && captured > 0 && rendered > 0))
        { row->setProperty("error", "Missing finite nonzero energy increments"); return false; }
        const double gain = 10. * std::log10(rendered / captured);
        if (stages.size() == 1) baselineGain = gain;
        const double difference = gain - baselineGain;
        row->setProperty("gainDb", gain); row->setProperty("relativeDb", difference);
        const bool passed = std::isfinite(gain) && std::abs(gain - absolute) <= .5 && std::abs(difference - relative) <= .5;
        row->setProperty("passed", passed); return passed;
    };
    const auto beginCapture = [&](HeldWorker* worker) {
        captureWorker = worker; captureDirectory = view.currentWorkerDirectory(); capturedFile = {};
        capturedSave = {}; capturedValid = false;
    };
    using PhaseMode = GraphicEqDesign::PhaseMode;
    const auto awaitHandoff = [&](const char* name, HeldWorker& old, uint64_t previous, PhaseMode phase) {
        auto* row = new juce::DynamicObject(); juce::var handoff(row); handoffs.add(handoff);
        row->setProperty("name", name); row->setProperty("oldPid", juce::int64(old.pid)); row->setProperty("passed", false);
        const bool completed = wait([&] {
            observeCapture(); const auto& status = view.observed.routeStatus;
            return ownerCurrent() && view.pendingGraphSequence > previous
                && status["graphSequence"].toString() == juce::String(std::to_string(view.pendingGraphSequence))
                && status["graphPhase"] == juce::var("completed") && bool(status["graphCommitted"])
                && bool(status["graphCleanupComplete"]) && !bool(status["graphRetiredForced"])
                && juce::int64(status["graphRetiredPid"]) == juce::int64(old.pid)
                && juce::int64(status["graphNewPid"]) == juce::int64(status["workerPid"])
                && view.controls.current() && juce::int64(view.controls.attachedPid()) == juce::int64(status["workerPid"])
                && (view.controls.attachedPid() != old.pid || view.controls.attachedCreated() != old.created)
                && view.graphFlow == SystemControlView::GraphFlow::idle && exitedZero(old);
        }, 20000);
        row->setProperty("route", view.observed.routeStatus.clone()); row->setProperty("capturedFile", capturedFile.getFullPathName());
        row->setProperty("captureSequence", juce::String(std::to_string(capturedSave.sequence)));
        row->setProperty("captureAcknowledged", capturedValid); row->setProperty("oldExited0", exitedZero(old));
        row->setProperty("requestFile", view.pendingGraphSession.getFullPathName());
        const auto request = juce::JSON::parse(view.pendingGraphSession);
        const bool state = capturedValid && listeningState(juce::JSON::parse(capturedFile)) && listeningState(request)
            && graphRequestIdentity(request, view.pendingGraphSequence, ownerPid, ownerCreated)
            && request["eqTextImport"]["kind"] == juce::var("graphic-eq")
            && (GraphicEqDesign::isLinearPhase(phase)
                ? request["eqTextImport"]["phaseMode"] == juce::var(GraphicEqDesign::phaseKey(phase))
                : request["eqTextImport"]["phaseMode"].isVoid())
            && view.session == view.pendingGraphSession && std::abs(view.controls.snapshot().lanes[control::masterLane].gainDb + 36.f) < 1e-4f
            && bool(view.controls.snapshot().flags & 1) == protection;
        row->setProperty("capturedAndRequestedLiveTuning", state);
        const bool passed = completed && state && retainCurrent() != nullptr;
        row->setProperty("passed", passed); captureWorker = nullptr; return passed;
    };

    do {
        const auto originalCopy = evidence.getChildFile("original-session.aura");
        juce::MemoryBlock trimBytes; float trim = 0;
        const auto slot = originalDocument["lanes"][0]["slots"][0];
        const bool trimZero = slot["builtin"] == juce::var("Trim") && trimBytes.fromBase64Encoding(slot["state"].toString())
            && trimBytes.getSize() == sizeof(trim);
        if (trimZero) std::memcpy(&trim, trimBytes.getData(), sizeof(trim));
        if (!check("original owned Trim session is retained before live changes", originalRead && originalBytes.getSize() > 0
            && session::shape(originalDocument) && double(originalDocument["master"]["gainDb"]) == -30.
            && originalDocument["protection"].isBool() && trimZero && trim == 0 && !originalCopy.exists()
            && original.copyFileTo(originalCopy))) break;
        report->setProperty("originalBytesFile", originalCopy.getFullPathName());
        if (!check("probe starts on one real exclusive route and confirmed original worker", ownerPid && ownerCreated && ownerCurrent()
            && view.observed.routeStatus["outputMode"] == juce::var("exclusive") && view.controls.current()
            && !view.inputTest.active() && !view.ownsAuthoring() && retainCurrent() != nullptr)) break;
        if (!check("real worker accepts conservative MASTER change", view.controls.send({0, control::Op::gainDb, control::masterLane, 0, -36.})
            && wait([&] { return ownerCurrent() && view.controls.current() && !view.controls.pendingCount()
                && view.controls.lastError().isEmpty() && std::abs(view.controls.snapshot().lanes[control::masterLane].gainDb + 36.f) < 1e-4f; }))) break;
        if (!check("baseline tone has minus36 dB submitted gain", toneStage("baseline", -36., 0.))) break;

        auto* old = retainCurrent();
        if (!check("first old worker handle is retained", old != nullptr)) break;
        beginCapture(old); const auto previous = view.pendingGraphSequence;
        const auto textFile = evidence.getChildFile("minimum-minus6.txt");
        if (!check("owned constant minus6 text is persisted once", !textFile.exists()
            && textFile.replaceWithText("GraphicEQ: 20 -6; 20000 -6\n"))) break;
        auto select = view.eqTextFileSelection();
        if (!check("actual file-selection callback admits the running route", bool(select))) break;
        select(textFile);
        if (!check("file import commits a real new worker and naturally retires the old", awaitHandoff("file-minimum", *old, previous, PhaseMode::minimumPhase))) break;
        if (!check("minimum-phase imported tone has minus42 dB submitted gain", toneStage("file-minus6", -42., -6.))) break;

        old = retainCurrent();
        if (!check("second old worker handle is retained", old != nullptr)) break;
        const auto exportedCurve = evidence.getChildFile("yourrack-short-linear-minus12.txt");
        {
            auto processor = std::make_unique<GraphicEqProcessor>(PhaseMode::shortLinearPhase);
            std::string error;
            if (!check("short linear source curve is valid before export",
                processor->setCurve({{{20, -12}, {20000, -12}}, 0}, error))) break;
            auto editor = std::make_unique<GraphicEqEditor>(*processor);
            auto exportSelection = editor->curveExportSelection();
            if (!check("production Curve EQ export selection accepts a new target", bool(exportSelection) && !exportedCurve.exists())) break;
            exportSelection(exportedCurve);
        }
        const auto exportedText = exportedCurve.loadFileAsString();
        if (!check("the exported text contains the selected short phase", exportedText.contains("# AURA phase: linear-short"))) break;
        beginCapture(old); const auto beforePaste = view.pendingGraphSequence;
        view.showEqTextPaste(exportedText);
        if (!check("production paste overlay opens without clipboard access", view.eqTextPaste != nullptr)) break;
        const auto* phase = dynamic_cast<juce::Button*>(view.eqTextPaste->findChildWithID("eqPasteShortLinear"));
        if (!check("paste opens with the exported short phase selected without touching the phase controls",
            phase && phase->getToggleState() && view.eqTextPaste->phaseMode() == PhaseMode::shortLinearPhase)) break;
        auto* apply = dynamic_cast<juce::Button*>(view.eqTextPaste->findChildWithID("eqPasteApply"));
        if (!check("actual paste apply button is enabled", apply && apply->isEnabled())) break;
        apply->triggerClick();
        if (!check("paste import commits a second real worker and retires its predecessor",
            awaitHandoff("paste-linear", *old, beforePaste, PhaseMode::shortLinearPhase))) break;
        const auto preparedRate = uint32_t(int(view.observed.routeStatus["workerPreparedRate"]));
        const auto budget = GraphicEqDesign::tapCount(preparedRate, PhaseMode::shortLinearPhase);
        const auto expectedLatency = budget ? MatrixConvolver::latencySamples + (budget - 2) / 2 : 0;
        report->setProperty("shortEqLatencyFrames", int(view.controls.snapshot().latency));
        if (!check("worker reports the short FIR delay for the admitted constant curve",
            expectedLatency && size_t(view.controls.snapshot().latency) == expectedLatency)) break;
        if (!check("short linear-phase imported tone has minus48 dB submitted gain", toneStage("paste-minus12", -48., -12.))) break;
    } while (false);

    captureWorker = nullptr;
    if (okay && verifyExistingInputRestart)
    {
        const auto adopted = view.session;
        const auto latency = view.controls.snapshot().latency;
        const auto beforeStop = view.configuration();
        const auto restartIntent = view.processingOnlyRestartWiring;
        if (restartIntent)
        {
            report->setProperty("retainedRestartRequest", juce::JSON::parse(restartIntent->configuration));
            report->setProperty("requestBeforeStop", beforeStop);
            report->setProperty("retainedRestartRevision", juce::int64(restartIntent->revision));
            report->setProperty("revisionBeforeStop", juce::int64(view.systemOutputBindingRevision));
        }
        report->setProperty("restartRequestCurrentBeforeStop", restartIntent
            && restartIntent->revision == view.systemOutputBindingRevision
            && restartIntent->configuration == juce::JSON::toString(beforeStop));
        view.onPowerPressed();
        const bool stopped = wait([&] { return !view.ownsRoute() && view.observed.cleanupComplete; }, 20000);
        const auto resumedSession = view.session;
        const bool prepared = stopped && view.preparedSystemWiringCurrent()
            && view.preparedSystemWiring->existingInputOnly && view.defaultLease.canClose();
        const auto adoptedState = juce::JSON::parse(adopted);
        const auto resumed = juce::JSON::parse(resumedSession);
        const bool sameLanes = juce::JSON::toString(resumed["lanes"]) == juce::JSON::toString(adoptedState["lanes"]);
        report->setProperty("restartPreparedAfterStop", prepared);
        report->setProperty("restartSessionAfterStop", resumedSession.getFullPathName());
        report->setProperty("restartSessionLanesExact", sameLanes);
        if (check("normal Stop retains the prepared existing input and the adopted short linear EQ",
            prepared && resumedSession != original && adoptedState["eqTextImport"]["phaseMode"] == juce::var("linear-short")
            && sameLanes))
        {
            report->setProperty("restartQueriesPendingAtStop", view.deviceQueriesPending());
            const bool powerReady = wait([&] { return view.start.isEnabled() && !view.deviceQueriesPending()
                && view.preparedSystemWiringCurrent(); }, 10000);
            report->setProperty("restartPowerReady", powerReady);
            if (powerReady) view.onPowerPressed();
            const bool running = powerReady && wait([&] { return view.audioRunning() && view.controls.current(); }, 15000);
            const bool held = running && retainCurrent() != nullptr;
            check("normal Power reopens the same existing input with the adopted DSP latency",
                running && held && view.session == resumedSession && view.observed.ownerCreated != ownerCreated
                && view.controls.snapshot().latency == latency && view.defaultLease.canClose() && !view.takeoverRequested
                && view.observed.routeStatus["sourceId"] == beforeStop["sourceId"]
                && view.observed.routeStatus["outputId"] == beforeStop["outputId"]);
            report->setProperty("restartRoute", view.observed.routeStatus.clone());
            report->setProperty("restartNotice", view.notice);
        }
    }
    // First failure goes directly to the existing owned Stop/cleanup path.
    view.requestClose(); const bool cleaned = wait([&] { return view.canClose(); }, 20000);
    bool allExited = !workers.empty();
    juce::Array<juce::var> exits;
    for (const auto& held : workers) {
        DWORD code = STILL_ACTIVE; const bool known = GetExitCodeProcess(held->handle, &code) != FALSE;
        auto* row = new juce::DynamicObject(); row->setProperty("pid", juce::int64(held->pid));
        row->setProperty("created", juce::String(std::to_string(held->created))); row->setProperty("exitCodeValid", known);
        row->setProperty("exitCode", juce::int64(code)); row->setProperty("exited0", exitedZero(*held));
        exits.add(juce::var(row)); allExited &= exitedZero(*held);
    }
    check("all retained workers exit naturally after bounded owned cleanup", cleaned && allExited && !view.ownsRoute()
        && !view.ownsAuthoring() && !view.inputTest.active() && !view.observed.forced);
    check("submitted sample peak stays within the fixed low-level guard", !safetyFailed);
    check("necessary native errors remain zero without imposing a zero-recovery claim", necessaryErrorsZero(view.observed.routeStatus));
    juce::MemoryBlock after;
    check("original session bytes and timestamp remain exact", originalRead && original.loadFileAsData(after)
        && originalBytes == after && original.getLastModificationTime() == originalTime);
    report->setProperty("cases", cases); report->setProperty("stages", stages); report->setProperty("identities", identities);
    report->setProperty("handoffs", handoffs); report->setProperty("workerExits", exits);
    report->setProperty("retainedOwnedHandlesExited", allExited); report->setProperty("canClose", cleaned);
    report->setProperty("finalRoute", view.observed.routeStatus.clone()); report->setProperty("passed", okay && cleaned && stages.size() == 3);
    return result;
}
}
