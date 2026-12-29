#pragma once
#include "SharedTransport.h"
#include "AudioThreadPriority.h"
#include "WorkerIdleWait.h"
#include "WorkerInputReady.h"
#include "DeadlineTiming.h"
#include "audio/ListeningEffectNames.h"
#include "audio/PluginLibrary.h"
#include "audio/ParametricEqProcessor.h"
#include "audio/QShelfProcessor.h"
#include "WorkerControlBridge.h"
#include "SessionSnapshot.h"
#include "LiveSessionReceipt.h"
#include "ReprepareSnapshot.h"
#include "PreparedTopology.h"
#include "WorkerPcmTrace.h"
#include "DiagnosticDirectory.h"
#include "ProcessingTimeMeter.h"
#include <algorithm>
#include <string>
#include <cstring>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace aura
{
// Main thread owns plugin construction/state/prepare; this thread owns process.
// It opens no capture/render endpoints and never changes system configuration.
class DspWorker final : public juce::Thread
{
  public:
    DspWorker() : Thread("AURA graph worker") {}
    ~DspWorker() override
    {
        signalThreadShouldExit();
        if (const auto event = inputReady.load(std::memory_order_acquire)) SetEvent(event);
        waitForThreadToExit(-1);
        if (const auto event = inputReady.exchange(nullptr)) CloseHandle(event);
        controls.reset(); // All editors die before their processors release.
        liveCurveTargets.clear();
        liveLinearTargets.clear();
        liveShelfTargets.clear();
        if (!resourcesReleased) engine.release();
    }
    juce::String initialise(const juce::String &name, const juce::File &session, const juce::File& snapshot = {},
                            bool requireInputReady = true)
    {
        timingEnabled = juce::SystemStats::getEnvironmentVariable("AURA_WORKER_TIMING", {}) == "1";
        if (timingEnabled)
        {
            LARGE_INTEGER frequency{};
            if (QueryPerformanceFrequency(&frequency)) timingFrequency = frequency.QuadPart;
            startupTiming[initialiseEntered] = timingTick();
        }
        if (!mapping.open(name.toWideCharPointer(), false))
            return "Invalid transport mapping.";
        const uint32_t declaredRate = mapping.data->sampleRate;
        if (!transport::unpreparedDeclaration(*mapping.data))
            return fail("Invalid worker sample-rate declaration.");
        selectedSampleRate = declaredRate;
        (void)processingTime.prepareWindows(selectedSampleRate);
        executionTimingEnabled = timingEnabled
            && juce::SystemStats::getEnvironmentVariable("AURA_WORKER_CPU_TIMING", {}) == "1";
        engine.setNodeTimingEnabled(timingEnabled
            && juce::SystemStats::getEnvironmentVariable("AURA_WORKER_NODE_TIMING", {}) == "1");
        selectedOwnerPid = mapping.data->ownerPid;
        inputReadyName = transport::workerInputReadyName(std::wstring(name.toWideCharPointer()));
        inputReadyRequired = requireInputReady;
        // The actual transport clock controls provider construction as well as
        // preparation. Historical session device hints must not select another
        // internal oversampling rate before the actual route is prepared.
        engine.rate = selectedSampleRate;
        if (!session.existsAsFile() || session.getSize() > 32 * 1024 * 1024)
            return fail("Missing/oversized worker session.");
        auto document = juce::JSON::parse(session.loadFileAsString());
        if (timingEnabled) startupTiming[sessionRead] = timingTick();
        if (document["audio"].isObject())
        {
            const auto numericRange = [](const juce::var& value, double low, double high)
            { const double number = value; return (value.isDouble() || value.isInt() || value.isInt64())
                && std::isfinite(number) && number >= low && number <= high; };
            if (!numericRange(document["audio"]["rate"], 8000, 384000)
                || !numericRange(document["audio"]["block"], 1, ProcessGraph::maxFrames))
                return fail("Invalid historical session audio clock / buffer.");
            document["audio"].getDynamicObject()->setProperty("rate", int(selectedSampleRate));
            document["audio"].getDynamicObject()->setProperty("block", int(transport::frames));
        }
        auto error = engine.loadSession(document, library);
        if (error.isNotEmpty())
            return fail(error);
        if (timingEnabled) startupTiming[sessionLoaded] = timingTick();
        if (snapshot != juce::File())
        {
            savedSession = std::make_unique<SessionSnapshot>();
            error = savedSession->reserve(snapshot);
            if (error.isNotEmpty()) return fail(error);
            liveDirectory = snapshot.getParentDirectory();
            stoppedSnapshot = snapshot;
        }
        diagnosticDirectory.select(liveDirectory);
        if (timingEnabled) startupTiming[snapshotReserved] = timingTick();
        error = engine.prepare(selectedSampleRate, transport::frames);
        if (error.isNotEmpty())
            return fail(error);
        if (timingEnabled) startupTiming[graphPrepared] = timingTick();
        const auto pcmTraceOption = juce::SystemStats::getEnvironmentVariable("AURA_WORKER_PCM_TRACE_SECONDS", {});
        if (pcmTraceOption.isNotEmpty())
            pcmTrace.prepare(pcmTraceOption, selectedSampleRate, document, engine.controlChangeGeneration(),
                             static_cast<uint32_t>(engine.pdcLatency), engine.getOversamplingFactor());
        // Take the immutable display snapshot before the DSP thread can run.
        // Its disk write need not block audio readiness.
        std::optional<topology::Snapshot> preparedTopology;
        if (liveDirectory != juce::File()) try
        {
            FILETIME created{}, exited{}, kernel{}, user{};
            if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
            {
                topology::Snapshot discovered;
                discovered.workerPid = GetCurrentProcessId();
                discovered.workerCreated = uint64_t(created.dwLowDateTime) | (uint64_t(created.dwHighDateTime) << 32);
                discovered.explicitRouting = engine.hasExplicitRouting();
                discovered.baseSampleRate = engine.rate;
                discovered.oversamplingFactor = engine.getOversamplingFactor();
                discovered.presentation = engine.presentation();
                for (const auto& endpoint : engine.routingEndpoints())
                {
                    auto endpointName = endpoint.displayName;
                    juce::String controlFamily;
                    bool offlineExcluded = false;
                    if (endpoint.slot >= 0)
                    {
                        const auto& lane = endpoint.lane < 0 ? engine.master : *engine.lanes[size_t(endpoint.lane)];
                        const auto& slot = *lane.slots[size_t(endpoint.slot)];
                        endpointName = slot.liveDisplayName();
                        if (slot.builtin.isNotEmpty() && slot.customName().isEmpty())
                        {
                            const auto translated = listeningEffectName(slot.builtin);
                            if (translated != slot.builtin) endpointName = translated;
                        }
                        offlineExcluded = slot.offlineExcluded;
                        if (slot.processor && !offlineExcluded && (slot.builtin == "intuitive-voicing" || slot.builtin == "intuitive-tone"))
                            controlFamily = slot.builtin;
                    }
                    discovered.endpoints.push_back({endpoint.id, endpointName.substring(0, 256), endpoint.lane,
                        endpoint.slot, endpoint.kind, endpoint.inputPorts,
                        endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane >= 0
                            && bool(engine.lanes[size_t(endpoint.lane)]->sessionRecord["cabinetVisible"]), offlineExcluded, endpoint.inputEndpoint, controlFamily});
                }
                for (const auto& edge : engine.routingConnections())
                    discovered.connections.push_back({edge.source, edge.sourceChannel, edge.destination,
                        edge.destinationChannel, edge.inputPort});
                preparedTopology = std::move(discovered);
            }
        }
        catch (...) {} // Optional UI discovery cannot prevent processing startup.
        controls = std::make_unique<WorkerControlBridge>(engine);
        if (liveDirectory != juce::File() && juce::SystemStats::getEnvironmentVariable("AURA_EDITOR_OPEN_TIMING", {}) == "1")
            controls->setEditorTimingFile(liveDirectory.getChildFile("editor-open-timing.json"));
        controls->setProcessingTimeProvider([this]
        {
            const auto value = processingTime.readWindows();
            return control::ProcessingTimeView{value.meanPercent, value.peakPercent,
                value.lastMilliseconds, value.blockMilliseconds, value.blocks, value.completedQpc};
        });
        controls->setSaveHandler([this](uint64_t seq) { return beginLiveSave(seq); },
            [this](uint64_t seq) { return pollLiveSave(seq); });
        if (!controls->initialise(std::wstring(name.toWideCharPointer()) + L"-Control", mapping.data->ownerPid))
            return fail("Cannot create independent worker control channel.");
        if (mapping.data->sampleRate != selectedSampleRate || !transport::unpreparedDeclaration(*mapping.data))
            return fail("Worker sample-rate declaration changed during preparation.");
        const auto history = engine.preparedInputHistory();
        const auto kind = history.kind == PreparedInputHistory::Kind::finite ? transport::HistoryKind::finite
            : history.kind == PreparedInputHistory::Kind::unknown ? transport::HistoryKind::unknown : transport::HistoryKind::unprepared;
        preparedAck = {static_cast<uint32_t>(engine.pdcLatency), selectedSampleRate, selectedSampleRate,
            kind, history.samples, history.warmupCoverageSamples};
        if (history.sampleRate != selectedSampleRate || !transport::validPreparedContract(preparedAck))
            return fail("Invalid prepared graph history contract.");
        mapping.data->latencySamples = engine.pdcLatency;
        mapping.data->preparedSampleRate = selectedSampleRate;
        mapping.data->historyKind = kind;
        mapping.data->historySamples = history.samples;
        mapping.data->warmupCoverageSamples = history.warmupCoverageSamples;
        if (timingEnabled) startupTiming[controlReady] = timingTick();
        // The cabinet has an explicit first editor for this new worker, even
        // when it appends to existing effects. Keep preparation off every
        // mixed/vendor graph. It never selects a slot or opens an editor.
        const auto& request = document["graphRequest"];
        const bool firstPanel = liveDirectory != juce::File{} && request.isObject()
            && request["prepareFirstEditor"].isBool()
            && bool(request["prepareFirstEditor"]) && juce::int64(request["ownerPid"]) == selectedOwnerPid
            && !engine.lanes.empty() && !engine.lanes.front()->slots.empty() && engine.master.slots.empty()
            && std::all_of(engine.lanes.front()->slots.begin(), engine.lanes.front()->slots.end(),
                [](const auto& slot) { return slot && slot->builtin.isNotEmpty(); })
            && std::all_of(engine.lanes.begin() + 1, engine.lanes.end(), [](const auto& lane) { return lane->slots.empty(); });
        if (!startThread()) return fail("Cannot start graph processing thread.");
        if (pcmTrace.isRequested())
            pcmTrace.retainNativeThread(static_cast<DWORD>(reinterpret_cast<uintptr_t>(getThreadId())));
        if (firstPanel) controls->prepareFirstEditorGraphics();
        // The DSP thread publishes readiness independently. The main thread
        // serves the first control snapshot only after initialise returns, so
        // cabinet discovery still sees the complete receipt before live state.
        if (preparedTopology) try { (void)topology::writePreparedTopology(liveDirectory, *preparedTopology); }
        catch (...) {} // Optional receipt failure cannot stop audio.
        return {};
    }
    void run() override
    {
        SetThreadDescription(GetCurrentThread(), L"YourRack DSP worker");
        transport::AudioThreadPriority priority(&threadPriorityResult);
        // Preserve the worker's ordinary-thread fallback if MMCSS is denied.
        // The WASAPI endpoint threads retain their existing strict policy.
        // Name/storage were prepared by the main owner. Open once before ready1;
        // keep this HANDLE alive until our native exit barrier in destruction.
        const HANDLE readyEvent = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, inputReadyName.c_str());
        inputReady.store(readyEvent, std::memory_order_release);
        if (!readyEvent && inputReadyRequired)
        { wakeFailure("Cannot open worker input-ready event."); return; }
        transport::WorkerIdleWait idleWait(!readyEvent); // Explicit offline fallback only.
        // Reflect worker processing lifetime for runtime RMS requests. This flag
        // does not replace the output-ticket fence or native thread exit barrier.
        engine.running.store(true, std::memory_order_release);
        struct RunningGuard
        {
            ProcessGraph& graph;
            ~RunningGuard() { graph.running.store(false, std::memory_order_release); }
        } runningGuard{engine};
        using namespace transport;
        auto &s = *mapping.data;
        if (!rateContractMatches())
        { rateFailure(); publishRateFailure(); return; }
        if (timingEnabled) startupTiming[dspReady] = timingTick();
        InterlockedExchange(&s.ready, 1);
        if (timingEnabled)
        {
            timingThreadId = GetCurrentThreadId();
        }
        uint64_t previous = 0;
        reprepareRequired = false;
        Packet input, output;
        while (!threadShouldExit() && !acquire(s.stop))
        {
            if (!rateContractMatches()) { rateFailure(); break; }
            // A lifecycle request can arrive while no input is queued. Stop
            // without processing another block against the old provider layout.
            if (engine.repreparePending())
            { processingFailure(9); reprepareRequired = code.load() == 9; break; }
            if (!pop(s.input, input))
            {
                if (readyEvent)
                {
                    // Auto-reset retains a producer signal across empty->wait.
                    // Coalesced signals are safe: drain the ring before waiting.
                    const auto waited = waitWorkerInput(readyEvent);
                    if (timingEnabled)
                    {
                        if (waited == WorkerInputWait::signalled) ++timingInputWakes;
                        else if (waited == WorkerInputWait::timeout) ++timingInputTimeouts;
                    }
                    if (waited == WorkerInputWait::failed)
                    { wakeFailure("Worker input-ready event wait failed."); break; }
                    continue;
                }
                const auto waited = idleWait.wait();
                if (waited == transport::WorkerIdleWait::Result::elapsed) ++highResolutionIdleWaits;
                else if (waited == transport::WorkerIdleWait::Result::unavailable) sleep(1);
                if (timingEnabled)
                {
                    if (waited == transport::WorkerIdleWait::Result::timeout) ++timingIdleTimeouts;
                    else if (waited == transport::WorkerIdleWait::Result::unavailable) ++timingIdleUnavailable;
                }
                continue;
            }
            auto* blockTiming = timingEnabled ? &timingTail.append(input.sequence, timingTick()) : nullptr;
            if (input.count == 0 || input.count > frames || input.sequence == 0 || input.flags
                || (previous && (previous == UINT64_MAX || input.sequence != previous + 1)))
            {
                processingFailure(7);
                break;
            }
            previous = input.sequence;
            if (pcmTrace.isEnabled()) pcmTrace.observeInput(input);
            const auto processStart = timingTick();
            if (blockTiming) blockTiming->processStartQpc = processStart;
            if (blockTiming && executionTimingEnabled) blockTiming->executionStart = executionSample();
            if (processStart && timingLastOutput)
                timingMaximumWakeTicks = std::max(timingMaximumWakeTicks, processStart - timingLastOutput);
            output = {};
            output.sequence = input.sequence;
            output.count = input.count;
            const float *inputs[] = {input.audio[0].data(), input.audio[1].data()};
            float *outputs[] = {output.audio[0].data(), output.audio[1].data()};
            const auto saveTicket = requestedSave.load(std::memory_order_acquire);
            if (engine.repreparePending())
            { processingFailure(9); reprepareRequired = code.load() == 9; break; }
            InterlockedExchange(&s.active, 1);
            if (pcmTrace.isEnabled()) pcmTrace.observeGeneration(engine.controlChangeGeneration());
            int64_t processingBegin = 0, processingEnd = 0;
            const bool processingBeginValid = ProcessingTimeMeter::queryCounter(processingBegin);
            engine.process(inputs, 2, outputs, 2, static_cast<int>(input.count));
            const bool processingEndValid = ProcessingTimeMeter::queryCounter(processingEnd);
            processingTime.record(input.count, processingBegin, processingEnd, processingBeginValid && processingEndValid);
            if (pcmTrace.isEnabled()) pcmTrace.observeGeneration(engine.controlChangeGeneration());
            if (blockTiming && executionTimingEnabled) blockTiming->executionEnd = executionSample();
            const auto processEnd = timingTick();
            if (blockTiming) blockTiming->processEndQpc = processEnd;
            if (processStart && processEnd >= processStart)
            {
                timingMaximumProcessTicks = std::max(timingMaximumProcessTicks, processEnd - processStart);
                timingProcessTicks += processEnd - processStart;
                ++timingBlocks;
            }
            InterlockedExchange(&s.active, 0);
            if (!rateContractMatches()) { rateFailure(); break; }
            const bool pluginFailed = engine.hasPluginFailure();
            if (pluginFailed || engine.needsReprepare())
            {
                processingFailure(9);
                // Retain a specific cause only when this processing failure won
                // and the plugin did not report a processing/topology failure.
                reprepareRequired = !pluginFailed && code.load() == 9;
                break;
            }
            if (blockTiming) blockTiming->pushBeginQpc = timingTick();
            if (!push(s.output, output))
            {
                processingFailure(8);
                break;
            }
            if (timingEnabled) timingLastOutput = timingTick();
            if (blockTiming) blockTiming->pushQpc = timingLastOutput;
            if (pcmTrace.isEnabled()) pcmTrace.published(input, output);
            if (saveTicket) completedSave.store(saveTicket, std::memory_order_release);
        }
        if (code.load() == 11) publishRateFailure();
        else
        {
            if (reprepareRequired && code.load() == 9 && acquire(s.ready) != 2)
            {
                constexpr char text[] = "Plugin latency or configuration changed; stopped preparation is required.";
                static_assert(sizeof(text) <= sizeof(s.initializationError));
                std::memcpy(s.initializationError, text, sizeof(text));
            }
            InterlockedExchange(&s.ready, code.load() ? 2 : 0);
        }
        timingAtExit = timingTick();
    }
    int exitCode() const noexcept
    {
        return code.load();
    }
    bool editorOpenWaiting() const
    { return !servicing && !code.load() && controls && controls->editorOpenWaiting(); }
    bool serviceMainThread()
    {
        if (servicing) return false;
        servicing = true;
        struct Guard { bool& active; ~Guard() { active = false; } } guard{servicing};
        if (selectedSampleRate && !rateContractMatches()) rateFailure();
        if (controls && !code.load()) controls->poll();
        if (selectedSampleRate && !rateContractMatches()) rateFailure();
        return !isThreadRunning() && finishSession();
    }

  private:
    friend struct WorkerShutdownTests; // Thread-exit scheduling/lifecycle checks.
    transport::AudioThreadPriority::Result threadPriorityResult;
    ProcessingTimeMeter processingTime;
    uint64_t highResolutionIdleWaits = 0; // Read only after thread exit.
    bool timingEnabled = false;
    bool executionTimingEnabled = false;
    enum StartupPoint { initialiseEntered, sessionRead, sessionLoaded, snapshotReserved, graphPrepared, controlReady, dspReady, startupPointCount };
    std::array<int64_t, startupPointCount> startupTiming{};
    DWORD timingThreadId = 0;
    int64_t timingFrequency = 0, timingMaximumProcessTicks = 0, timingMaximumWakeTicks = 0;
    int64_t timingProcessTicks = 0, timingLastOutput = 0, timingAtExit = 0;
    uint64_t timingBlocks = 0;
    uint64_t timingIdleTimeouts = 0, timingIdleUnavailable = 0;
    uint64_t timingInputWakes = 0, timingInputTimeouts = 0;
    transport::WorkerTimingTail timingTail;
    static transport::WorkerBlockTiming::ExecutionSample executionSample() noexcept
    {
        transport::WorkerBlockTiming::ExecutionSample sample;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
        {
            sample.error = GetLastError();
            if (!sample.error) sample.error = ERROR_GEN_FAILURE;
            return sample;
        }
        sample.valid = true;
        sample.kernel100ns = uint64_t(kernel.dwLowDateTime) | (uint64_t(kernel.dwHighDateTime) << 32);
        sample.user100ns = uint64_t(user.dwLowDateTime) | (uint64_t(user.dwHighDateTime) << 32);
        return sample;
    }
    int64_t timingTick() const noexcept
    {
        if (!timingEnabled || !timingFrequency) return 0;
        LARGE_INTEGER tick{};
        return QueryPerformanceCounter(&tick) ? tick.QuadPart : 0;
    }
    void writeTiming() const noexcept try
    {
        // Main owner, after processing run() has returned. Diagnostic failure
        // never changes graph save/worker health, gain or transport behavior.
        if (!timingEnabled || diagnosticDirectory.error() || diagnosticDirectory.directory() == juce::File()) return;
        auto* data = new juce::DynamicObject;
        const juce::var retained(data);
        const auto us = [&](int64_t ticks) { return timingFrequency > 0 ? double(ticks) * 1e6 / double(timingFrequency) : -1.; };
        data->setProperty("sampleRate", int(selectedSampleRate));
        data->setProperty("oversampling", engine.getOversamplingFactor());
        data->setProperty("internalSampleRate", engine.internalSampleRate());
        data->setProperty("internalBlockSize", engine.internalBlockSize());
        data->setProperty("blocks", juce::int64(timingBlocks));
        data->setProperty("maximumProcessUs", us(timingMaximumProcessTicks));
        data->setProperty("meanProcessUs", timingBlocks ? us(timingProcessTicks) / double(timingBlocks) : -1.);
        data->setProperty("maximumOutputToNextInputUs", us(timingMaximumWakeTicks));
        data->setProperty("lastOutputToExitUs", timingLastOutput ? us(timingAtExit - timingLastOutput) : -1.);
        data->setProperty("highResolutionIdleWaits", juce::int64(highResolutionIdleWaits));
        data->setProperty("idleWaitTimeouts", juce::String(std::to_string(timingIdleTimeouts)));
        data->setProperty("idleWaitUnavailable", juce::String(std::to_string(timingIdleUnavailable)));
        data->setProperty("inputReadyEvent", inputReady.load() != nullptr);
        data->setProperty("inputReadyWakes", juce::String(std::to_string(timingInputWakes)));
        data->setProperty("inputReadyTimeouts", juce::String(std::to_string(timingInputTimeouts)));
        data->setProperty("ownerPid", juce::int64(selectedOwnerPid));
        data->setProperty("workerPid", juce::int64(GetCurrentProcessId()));
        if (executionTimingEnabled)
        {
            if (timingThreadId) data->setProperty("processingThreadId", juce::int64(timingThreadId));
            data->setProperty("threadExecutionTiming", "GetThreadTimes; raw cumulative kernel/user 100ns accounting; measurement granularity is not guaranteed. Counter queries are inside QPC process brackets and add overhead. Only this DSP thread, excluding plugin helper threads; wall minus accounting is not an isolated preemption/wait diagnosis. Readers must require matching thread identity, valid monotonic samples and contiguous sequences before differencing; otherwise execution is unknown. valid=false/error=0 means not sampled.");
        }
        data->setProperty("qpcFrequency", juce::String(timingFrequency));
        static constexpr std::array<const char*, startupPointCount> startupFields{"initialiseEntered", "sessionRead",
            "sessionLoaded", "snapshotReserved", "graphPrepared", "controlReady", "dspReady"};
        auto* startup = new juce::DynamicObject;
        for (std::size_t i = 0; i < startupTiming.size(); ++i)
            startup->setProperty(startupFields[i], juce::String(startupTiming[i]));
        data->setProperty("startupQpc", juce::var(startup));
        if (const auto nodes = engine.nodeTimingReport(); !nodes.isVoid())
            data->setProperty("nodeTiming", nodes);
        data->setProperty("recentBlockCapacity", int(transport::WorkerTimingTail::capacity));
        data->setProperty("recentBlockTotal", juce::String(std::to_string(timingTail.total)));
        data->setProperty("recentBlocksTruncated", timingTail.total > transport::WorkerTimingTail::capacity);
        juce::Array<juce::var> blocks;
        for (uint32_t index = 0; index < timingTail.count(); ++index)
        {
            const auto& block = timingTail.oldest(index);
            auto* record = new juce::DynamicObject;
            record->setProperty("sequence", juce::String(std::to_string(block.sequence)));
            record->setProperty("popAfterQpc", juce::String(block.popQpc));
            record->setProperty("processStartQpc", juce::String(block.processStartQpc));
            record->setProperty("processEndQpc", juce::String(block.processEndQpc));
            record->setProperty("pushBeginQpc", juce::String(block.pushBeginQpc));
            record->setProperty("pushAfterQpc", juce::String(block.pushQpc));
            if (executionTimingEnabled)
            {
                const auto addSample = [&](const char* key, const transport::WorkerBlockTiming::ExecutionSample& sample)
                {
                    auto* measured = new juce::DynamicObject;
                    measured->setProperty("valid", sample.valid);
                    measured->setProperty("error", juce::int64(sample.error));
                    if (sample.valid)
                    {
                        measured->setProperty("kernel100ns", juce::String(std::to_string(sample.kernel100ns)));
                        measured->setProperty("user100ns", juce::String(std::to_string(sample.user100ns)));
                    }
                    record->setProperty(key, juce::var(measured));
                };
                addSample("executionStart", block.executionStart);
                addSample("executionEnd", block.executionEnd);
            }
            blocks.add(juce::var(record));
        }
        data->setProperty("recentBlocks", blocks);
        data->setProperty("mmcssRegistered", threadPriorityResult.registered);
        data->setProperty("mmcssRegistrationError", juce::int64(threadPriorityResult.registrationError));
        data->setProperty("mmcssReverted", threadPriorityResult.reverted);
        data->setProperty("workerCode", code.load());
        data->setProperty("claimLimit", "QPC wall time includes preemption. Compare only matching owner/worker/request/sequence with equal positive same-host QPC frequency. Publication lies inside push begin/after; overlapping deadline-check brackets have unknown order. Pop-after is not the exact dequeue instant. The fixed tail can truncate; require the expected sequence to be present. Output-to-next-input includes source cadence and idle wait, not isolated scheduler delay. Exit includes shutdown. No acoustic or guaranteed deadline claim.");
        const auto path = diagnosticDirectory.directory().getChildFile("worker-timing-" + juce::String(GetCurrentProcessId()) + ".json");
        const auto json = juce::JSON::toString(retained);
        const HANDLE file = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        WriteFile(file, json.toRawUTF8(), static_cast<DWORD>(json.getNumBytesAsUTF8()), &written, nullptr);
        CloseHandle(file);
    }
    catch (...) {} // Optional diagnostics cannot prevent normal cleanup/save.
    friend struct LiveSessionTests; // Real synthetic worker/fence regression.
    DWORD liveHealth() const
    {
        if (transport::acquire(mapping.data->stop) || threadShouldExit()) return ERROR_OPERATION_ABORTED;
        if (!rateContractMatches() || code.load() || transport::acquire(mapping.data->ready) != 1
            || !isThreadRunning() || engine.repreparePending() || engine.pluginFailure().isNotEmpty()) return ERROR_INVALID_STATE;
        return ERROR_SUCCESS;
    }
    DWORD beginLiveSave(uint64_t sequence)
    {
        if (liveDirectory == juce::File()) return ERROR_NOT_SUPPORTED;
        if (const auto error = liveHealth()) return error;
        requestedSave.store(0, std::memory_order_release);
        liveCurveTargets.clear();
        liveLinearTargets.clear();
        liveShelfTargets.clear();
        try
        {
            liveDestination = std::make_unique<SessionSnapshot>();
            if (liveDestination->reserve(liveSessionFile(liveDirectory, sequence)).isNotEmpty())
            { const auto error = liveDestination->reserveError(); liveDestination.reset(); return error; }
            // The bridge froze editor input before entering this handler. FIR
            // design/priming/fades are worker-local, outside the IPC command
            // queue; wait for these exact targets before publishing the fence.
            const auto captureTargets = [this](const Lane& lane)
            {
                for (const auto& slot : lane.slots)
                {
                    if (auto* curve = dynamic_cast<GraphicEqProcessor*>(slot->processor.get());
                        curve && curve->liveCurveEditPending())
                        liveCurveTargets.emplace_back(curve, curve->requestedCurveGeneration());
                    if (auto* peq = dynamic_cast<ParametricEqProcessor*>(slot->processor.get());
                        peq && peq->phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase
                        && (peq->linearEditPending() || !peq->linearRequestedIsAudible()))
                        liveLinearTargets.emplace_back(peq, peq->settings());
                    if (auto* shelf = dynamic_cast<QShelfProcessor*>(slot->processor.get());
                        shelf && shelf->isLinear() && (shelf->linearEditPending() || !shelf->linearRequestedIsAudible()))
                        liveShelfTargets.emplace_back(shelf, shelf->settings());
                }
            };
            for (const auto& lane : engine.lanes) captureTargets(*lane);
            captureTargets(engine.master);
            liveSequence = sequence; liveDeadline = GetTickCount64() + 1000;
            if (liveCurveTargets.empty() && liveLinearTargets.empty() && liveShelfTargets.empty())
                requestedSave.store(sequence, std::memory_order_release);
            return ERROR_IO_PENDING;
        }
        catch (const std::bad_alloc&)
        { liveCurveTargets.clear(); liveLinearTargets.clear(); liveShelfTargets.clear(); liveDestination.reset(); liveSequence = 0; return ERROR_NOT_ENOUGH_MEMORY; }
        catch (...)
        { liveCurveTargets.clear(); liveLinearTargets.clear(); liveShelfTargets.clear(); liveDestination.reset(); liveSequence = 0; return ERROR_UNHANDLED_EXCEPTION; }
    }
    DWORD pollLiveSave(uint64_t sequence)
    {
        if (sequence != liveSequence || !liveDestination) return ERROR_INVALID_STATE;
        auto finish = [&](DWORD result)
        {
            requestedSave.store(0, std::memory_order_release);
            liveCurveTargets.clear();
            liveLinearTargets.clear();
            liveShelfTargets.clear();
            liveDestination.reset(); liveSequence = 0;
            return result;
        };
        if (const auto error = liveHealth()) return finish(error);
        // Absolute expiration wins even if the old ticket completed late.
        if (GetTickCount64() >= liveDeadline) return finish(ERROR_TIMEOUT);
        for (const auto& target : liveCurveTargets)
        {
            if (target.first->liveCurveEditPending()) return ERROR_IO_PENDING;
            if (target.first->audibleCurveGeneration() < target.second) return finish(ERROR_INVALID_DATA);
        }
        for (const auto& target : liveLinearTargets)
        {
            // A rejected target remains in the PEQ controls. Never disguise it
            // as the previous audible tuning, including a later explicit SAVE.
            if (target.first->settings() != target.second) return finish(ERROR_INVALID_DATA);
            if (target.first->linearEditPending()) return ERROR_IO_PENDING;
            if (!target.first->linearRequestedIsAudible() || target.first->linearAudibleSettings() != target.second)
                return finish(ERROR_INVALID_DATA);
        }
        for (const auto& [shelf, settings] : liveShelfTargets)
        {
            if (shelf->settings() != settings) return finish(ERROR_INVALID_DATA);
            if (shelf->linearEditPending()) return ERROR_IO_PENDING;
            if (!shelf->linearRequestedIsAudible()) return finish(ERROR_INVALID_DATA);
        }
        if (!requestedSave.load(std::memory_order_acquire))
        {
            // Audio must process a new block after message-owner adoption, not
            // satisfy this save with an earlier design/transition block.
            requestedSave.store(sequence, std::memory_order_release);
            return ERROR_IO_PENDING;
        }
        if (completedSave.load(std::memory_order_acquire) != sequence) return ERROR_IO_PENDING;
        juce::String error; juce::var state;
        try { state = engine.workerSession(&error); }
        catch (const std::exception&) { return finish(ERROR_UNHANDLED_EXCEPTION); }
        catch (...) { return finish(ERROR_UNHANDLED_EXCEPTION); }
        if (const auto health = liveHealth()) return finish(health);
        if (error.isNotEmpty() || !state.isObject()) return finish(ERROR_INVALID_DATA);
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return finish(GetLastError());
        const uint64_t identity = uint64_t(created.dwLowDateTime) | (uint64_t(created.dwHighDateTime) << 32);
        state.getDynamicObject()->setProperty("liveCapture", makeLiveCapture(sequence, GetCurrentProcessId(), identity));
        error = liveDestination->write(state); // Write, flush and actual close precede success ack.
        if (const auto health = liveHealth()) return finish(health);
        return finish(error.isEmpty() ? ERROR_SUCCESS : ERROR_WRITE_FAULT);
    }
    bool rateContractMatches() const noexcept
    {
        return selectedSampleRate && mapping.data && mapping.data->signature == transport::magic
            && mapping.data->protocol == transport::version && mapping.data->bytes == sizeof(transport::Shared)
            && mapping.data->ownerPid == selectedOwnerPid && transport::validPreparedContract(preparedAck)
            && transport::preparedContract(*mapping.data) == preparedAck;
    }
    void rateFailure() noexcept
    {
        processingFailure(11);
        signalThreadShouldExit();
        if (const auto event = inputReady.load(std::memory_order_acquire)) SetEvent(event);
    }
    void wakeFailure(const char* text) noexcept
    {
        processingFailure(12);
        if (code.load() == 11) { publishRateFailure(); return; }
        if (transport::acquire(mapping.data->ready) == 2) return;
        const auto bytes = std::min(std::strlen(text), sizeof(mapping.data->initializationError) - 1);
        std::memcpy(mapping.data->initializationError, text, bytes);
        mapping.data->initializationError[bytes] = 0;
        InterlockedExchange(&mapping.data->ready, 2);
    }
    void processingFailure(int failure) noexcept
    {
        // The message-thread rate guard can run during a process callback.
        // Preserve whichever processing/control failure was observed first.
        int expected = 0; code.compare_exchange_strong(expected, failure);
    }
    void publishRateFailure() noexcept
    {
        if (transport::acquire(mapping.data->ready) == 2) return;
        constexpr char text[] = "Worker prepared sample-rate/history contract changed.";
        std::memcpy(mapping.data->initializationError, text, sizeof(text));
        InterlockedExchange(&mapping.data->ready, 2);
    }
    bool finishSession()
    {
        // Never get plugin state concurrently with Engine::process or editor
        // activity. JUCE's flag proves run/process returned, not the full
        // native thread/TLS-exit HANDLE barrier used by process ownership.
        if (!waitForThreadToExit(0)) return false;
        if (selectedSampleRate && !rateContractMatches()) rateFailure();
        if (code.load() == 11) publishRateFailure();
        if (finalizing) return false;
        if (finalized) return true;
        finalizing = true;
        const auto processingGeneration = engine.controlChangeGeneration();
        const auto processingResult = code.load();
        controls.reset();
        requestedSave.store(0, std::memory_order_release);
        liveCurveTargets.clear(); liveLinearTargets.clear(); liveShelfTargets.clear(); liveDestination.reset(); liveSequence = 0;
        writeTiming();
        // Deactivate after process returned, before state capture. CLAP host
        // parameter edits queued after the last block may only be flushed on
        // the main thread when inactive; getStateInformation handles that.
        engine.release(); resourcesReleased = true;
        const bool reprepare = reprepareRequired && code.load() == 9 && rateContractMatches()
            && engine.pluginFailure().isEmpty();
        const auto stopSignal = savedSession && !code.load() ? transport::acquire(mapping.data->stop) : 0;
        if (savedSession && (reprepare || stopSignal))
        {
            juce::String error;
            try
            {
                if (!reprepare && stopSignal == static_cast<LONG>(transport::StopReason::retiredAfterHandoff))
                    error = savedSession->releaseUnused();
                else
                {
                    auto state = engine.session(&error);
                    if (error.isEmpty()) error = savedSession->write(state);
                }
                if (reprepare && error.isEmpty() && rateContractMatches() && engine.pluginFailure().isEmpty())
                    (void)writeReprepareReceipt(stoppedSnapshot, GetCurrentProcessId());
            }
            catch (...) { error = "Stopped plugin state capture failed."; }
            if (error.isNotEmpty() && !reprepare)
            {
                processingFailure(10);
                error.copyToUTF8(mapping.data->initializationError, sizeof(mapping.data->initializationError));
                InterlockedExchange(&mapping.data->ready, 2);
            }
        }
        savedSession.reset();
        // Diagnostic flushing must not precede the user's stopped-session save.
        if (pcmTrace.isRequested())
            pcmTrace.writeOnce(diagnosticDirectory.directory(), GetCurrentProcessId(), selectedOwnerPid,
                               processingGeneration, processingResult);
        finalizing = false; finalized = true; return true;
    }

  private:
    juce::String fail(const juce::String &error)
    {
        error.copyToUTF8(mapping.data->initializationError, sizeof(mapping.data->initializationError));
        InterlockedExchange(&mapping.data->ready, 2);
        return error;
    }
    transport::Mapping mapping;
    std::wstring inputReadyName;
    std::atomic<HANDLE> inputReady{nullptr};
    static_assert(std::atomic<HANDLE>::is_always_lock_free);
    bool inputReadyRequired = true;
    // In particular, constructing LV2 scans the system bundle paths.
    // The stopped worker loads only formats used by its current session.
    PluginLibrary library{PluginLibrary::FormatLoading::onDemand};
    ProcessGraph engine;
    transport::WorkerPcmTrace pcmTrace;
    std::unique_ptr<WorkerControlBridge> controls;
    std::unique_ptr<SessionSnapshot> savedSession;
    std::unique_ptr<SessionSnapshot> liveDestination;
    // Message-owner only, within the immutable prepared graph lifetime. Never
    // accessed/allocated by audio; cleared before any processor can release.
    std::vector<std::pair<GraphicEqProcessor*, std::uint64_t>> liveCurveTargets;
    std::vector<std::pair<ParametricEqProcessor*, ParametricEqProcessor::Settings>> liveLinearTargets;
    std::vector<std::pair<QShelfProcessor*, QShelfSettings>> liveShelfTargets;
    juce::File liveDirectory;
    transport::DiagnosticDirectory diagnosticDirectory;
    juce::File stoppedSnapshot;
    uint64_t liveSequence = 0, liveDeadline = 0;
    // Audio callback never waits, allocates, captures state or writes a file.
    std::atomic<uint64_t> requestedSave{0}, completedSave{0};
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    bool finalized = false, finalizing = false, servicing = false, resourcesReleased = false;
    bool reprepareRequired = false; // DSP writer; main owner reads after native exit.
    std::atomic<int> code{0};
    uint32_t selectedSampleRate = 0;
    uint32_t selectedOwnerPid = 0;
    transport::PreparedContract preparedAck{};
};
} // namespace aura
