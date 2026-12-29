#include "audio/ParametricEqProcessor.h"
#include "audio/CrossfeedProcessor.h"
#include "audio/ChannelAlignmentProcessor.h"
#include "audio/StereoFieldProcessor.h"
#include "audio/MatrixIrProcessor.h"
#include "audio/EqTextImport.h"
#include "audio/PeakLimiterProcessor.h"
#include "audio/CompressorProcessor.h"
#include "audio/DynamicEqProcessor.h"
#include "audio/QShelfProcessor.h"
#include "audio/PluginLibrary.h"
#include "transport/WorkerProcess.h"
#include "transport/WorkerControlClient.h"
#include "transport/WorkerControlBridge.h"
#include "transport/SessionSnapshot.h"
#include "transport/DspWorker.h"
#include "transport/SystemRoute.h"
#include "transport/PreparedTopology.h"
#include "ui/WorkerMixer.h"
#include "ui/SystemControlView.h"
#include "ui/MatrixIrEditor.h"
#include "ui/NativeAuthoringHost.h"
#include "session/SessionSchema.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <thread>

namespace aura
{
namespace
{
bool hasSessionSlots(const juce::var& document, uint32_t lane = 0, int minimum = 1)
{
    if (!session::shape(document)) return false;
    const juce::var* channel = &document["master"];
    if (lane != control::masterLane)
    {
        const auto* lanes = document["lanes"].getArray();
        if (!lanes || lane >= uint32_t(lanes->size())) return false;
        channel = &lanes->getReference(int(lane));
    }
    if (!channel->isObject()) return false;
    const auto* slots = (*channel)["slots"].getArray();
    if (!slots || slots->size() < minimum || slots->size() > int(control::maxSlots)) return false;
    for (const auto& slot : *slots)
        if (!slot.isObject() || !slot["state"].isString() || slot["state"].toString().isEmpty()) return false;
    return true;
}
}
struct WorkerShutdownTests
{
    using VstRestart = int (*)(int32_t);
    using VstCounter = uint64_t (*)(int);
    struct VstRestartReport
    {
        bool ready = false, pcm = false, normalFlags = false, latched = false, stopped = false;
        bool lifecycleDeferred = false, noFurtherProcess = false, bookkeeping = false, snapshot = false;
        bool sameInstanceRejected = false, freshInstance = false, freshPcm = false, freshState = false;
        bool oldLatencyRetained = false, freshLatency = false;
        int freshPdc = -1, freshPluginLatency = -1, firstMismatch = -1;
        float observedMismatch = 0, expectedMismatch = 0;
        juce::String freshError;
    };
    static VstRestartReport vstRestart(const juce::File& session, const juce::File& saved, int32_t flags,
        bool offThread, VstRestart restart, VstCounter lifecycle, VstCounter state, int (*setGain)(float),
        int (*requestLatency)(uint32_t) = nullptr)
    {
        VstRestartReport report;
        const auto counts = [&]
        {
            std::array<uint64_t, 5> result{};
            for (int i = 0; i < int(result.size()); ++i) result[size_t(i)] = lifecycle(i);
            return result;
        };
        const auto wait = [](auto predicate)
        {
            const auto deadline = GetTickCount64() + 3000;
            while (!predicate()) { if (GetTickCount64() >= deadline) return false; Sleep(1); }
            return true;
        };
        constexpr uint32_t requestedDelay = 17;
        const auto pcm = [&](transport::Mapping& audio, uint64_t sequence, float expected, uint32_t delay = 0)
        {
            transport::Packet input{}, output{}; input.sequence = sequence; input.count = transport::frames;
            for (auto& channel : input.audio) channel.fill(.2f);
            if (!transport::push(audio.data->input, input)
                || !wait([&] { return transport::pop(audio.data->output, output); })) return false;
            bool valid = output.sequence == sequence && output.count == input.count && !output.flags;
            for (const auto& channel : output.audio)
                for (size_t frame = 0; frame < channel.size(); ++frame)
                {
                    const float wanted = frame < delay ? 0.f : expected;
                    const bool correct = std::isfinite(channel[frame]) && std::abs(channel[frame] - wanted) < 2e-6f;
                    if (delay && !correct && report.firstMismatch < 0)
                    { report.firstMismatch = int(frame); report.observedMismatch = channel[frame]; report.expectedMismatch = wanted; }
                    valid &= correct;
                }
            return valid;
        };
        uint64_t oldComponents = 0, oldControllers = 0, destroyedComponents = 0, destroyedControllers = 0;
        {
            transport::Mapping audio;
            const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraVstRestart");
            if (!audio.open(name, true)) return report;
            DspWorker worker;
            if (worker.initialise(juce::String(name.c_str()), session, saved, false).isNotEmpty()) return report;
            report.ready = wait([&] { return transport::acquire(audio.data->ready) == 1; })
                && worker.engine.running.load(std::memory_order_acquire);
            report.pcm = report.ready && pcm(audio, 1, .1f);
            const auto prepared = counts(); const auto values = lifecycle(9), titles = lifecycle(10);
            report.normalFlags = restart(4 | 16) && lifecycle(9) > values && lifecycle(10) > titles
                && !worker.engine.repreparePending() && worker.isThreadRunning() && counts() == prepared;
            const bool changed = setGain(.6f) == 1 && (!requestLatency || requestLatency(requestedDelay) == 1);
            const auto& processor = worker.engine.lanes[0]->slots[0]->processor;
            report.oldLatencyRetained = !requestLatency || (changed && processor->getLatencySamples() == 0
                && worker.engine.pdcLatency == 0);
            const auto processed = state(4); const auto beforeValues = lifecycle(9), beforeTitles = lifecycle(10);
            bool requested = false;
            if (offThread)
            {
                // Deliberately omit the message loop: the receipt itself must
                // latch pending before ComponentRestarter can dispatch later.
                std::thread request([&] { requested = restart(flags) != 0; }); request.join();
            }
            else requested = restart(flags) != 0;
            report.latched = requested && worker.engine.repreparePending();
            report.stopped = worker.waitForThreadToExit(3000) && worker.exitCode() == 9
                && !worker.engine.running.load(std::memory_order_acquire) && transport::acquire(audio.data->ready) == 2;
            report.lifecycleDeferred = report.stopped && counts() == prepared;
            report.noFurtherProcess = report.stopped && state(4) == processed;
            if (offThread)
            {
                // A main-thread unrelated flag flushes the queued combined
                // notification without itself requesting parameter bookkeeping.
                requested &= restart(128) != 0;
            }
            report.bookkeeping = requested && counts() == prepared && worker.engine.repreparePending()
                && (!(flags & 4) || lifecycle(9) > beforeValues) && (!(flags & 16) || lifecycle(10) > beforeTitles);
            const bool captured = changed && report.stopped && worker.serviceMainThread()
                && readReprepareReceipt(saved, GetCurrentProcessId());
            const auto savedDocument = juce::JSON::parse(saved), original = juce::JSON::parse(session);
            report.snapshot = captured && hasSessionSlots(savedDocument) && hasSessionSlots(original)
                && savedDocument["lanes"][0]["slots"][0]["state"] != original["lanes"][0]["slots"][0]["state"];
            const auto released = counts();
            report.sameInstanceRejected = worker.engine.prepare(48000, transport::frames).contains("fresh plugin instance")
                && counts() == released;
            oldComponents = lifecycle(5); oldControllers = lifecycle(6);
            destroyedComponents = lifecycle(7); destroyedControllers = lifecycle(8);
        }
        const bool reclaimed = state(5) == 0 && lifecycle(11) == 0
            && lifecycle(7) > destroyedComponents && lifecycle(8) > destroyedControllers;
        if (!report.snapshot || !reclaimed) return report;
        {
            transport::Mapping audio;
            const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraVstFreshRestart");
            if (!audio.open(name, true)) return report;
            DspWorker worker;
            report.freshError = worker.initialise(juce::String(name.c_str()), saved, {}, false);
            if (report.freshError.isNotEmpty()) return report;
            report.freshInstance = lifecycle(5) == oldComponents + 1 && lifecycle(6) == oldControllers + 1
                && !worker.engine.repreparePending() && wait([&] { return transport::acquire(audio.data->ready) == 1; });
            const auto delay = requestLatency ? requestedDelay : 0;
            report.freshPdc = worker.engine.pdcLatency;
            report.freshPluginLatency = worker.engine.lanes[0]->slots[0]->processor->getLatencySamples();
            report.freshLatency = report.freshPdc == int(delay) && report.freshPluginLatency == int(delay);
            report.freshPcm = report.freshInstance && pcm(audio, 1, .12f, delay);
            InterlockedExchange(&audio.data->stop, 1); worker.signalThreadShouldExit();
            if (worker.waitForThreadToExit(3000) && worker.serviceMainThread() && !worker.exitCode())
            {
                juce::String error; const auto restored = worker.engine.session(&error);
                const auto savedDocument = juce::JSON::parse(saved);
                report.freshState = error.isEmpty() && hasSessionSlots(restored) && hasSessionSlots(savedDocument)
                    && restored["lanes"][0]["slots"][0]["state"] == savedDocument["lanes"][0]["slots"][0]["state"];
            }
        }
        return report;
    }
    struct SchedulingReport
    {
        struct NativePriority
        {
            bool captured = false, processValid = false, threadValid = false;
            DWORD processId = 0, threadId = 0, processClass = 0, processError = 0, threadError = 0;
            int threadPriority = THREAD_PRIORITY_ERROR_RETURN;
            static NativePriority read()
            {
                NativePriority value; value.captured = true;
                value.processId = GetCurrentProcessId(); value.threadId = GetCurrentThreadId();
                value.processClass = GetPriorityClass(GetCurrentProcess()); value.processValid = value.processClass != 0;
                value.processError = value.processValid ? ERROR_SUCCESS : GetLastError();
                value.threadPriority = GetThreadPriority(GetCurrentThread()); value.threadValid = value.threadPriority != THREAD_PRIORITY_ERROR_RETURN;
                value.threadError = value.threadValid ? ERROR_SUCCESS : GetLastError();
                return value;
            }
            juce::var json() const
            {
                auto* value = new juce::DynamicObject;
                value->setProperty("captured", captured); value->setProperty("processId", juce::int64(processId));
                value->setProperty("threadId", juce::int64(threadId)); value->setProperty("processClass", juce::int64(processClass));
                value->setProperty("processValid", processValid); value->setProperty("processError", juce::int64(processError));
                value->setProperty("threadPriority", threadPriority); value->setProperty("threadValid", threadValid);
                value->setProperty("threadError", juce::int64(threadError)); return juce::var(value);
            }
        } before, after;
        bool ready = false, processed = false, stopped = false, priorityUnchanged = false;
        transport::AudioThreadPriority::Result priority;
        uint64_t highResolutionIdleWaits = 0;
    };
    static SchedulingReport scheduling(const juce::File& session, float expected, bool malformed)
    {
        SchedulingReport report;
        report.before = SchedulingReport::NativePriority::read();
        const auto processPriority = report.before.processClass;
        const auto callerPriority = report.before.threadPriority;
        transport::Mapping audio;
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraScheduling");
        if (!audio.open(name, true)) return report;
        DspWorker worker;
        if (worker.initialise(juce::String(name.c_str()), session, {}, false).isNotEmpty()) return report;
        auto wait = [](auto predicate)
        {
            const auto deadline = GetTickCount64() + 3000;
            while (!predicate()) { if (GetTickCount64() >= deadline) return false; Sleep(1); }
            return true;
        };
        report.ready = wait([&] { return transport::acquire(audio.data->ready) == 1; });
        transport::Packet input{}, output{};
        input.sequence = malformed ? 0 : 1; input.count = transport::frames;
        for (auto& channel : input.audio) channel.fill(.2f);
        if (report.ready && transport::push(audio.data->input, input))
        {
            if (malformed)
                report.processed = wait([&] { return !worker.isThreadRunning(); }) && worker.exitCode() == 7
                    && transport::acquire(audio.data->ready) == 2;
            else if (wait([&] { return transport::pop(audio.data->output, output); }))
            {
                report.processed = output.sequence == 1 && output.count == input.count && output.flags == 0;
                for (const auto& channel : output.audio)
                    for (const auto sample : channel)
                        report.processed &= std::isfinite(sample) && std::abs(sample - expected) < 2e-6f;
            }
        }
        InterlockedExchange(&audio.data->stop, 1);
        worker.signalThreadShouldExit();
        report.stopped = worker.waitForThreadToExit(3000);
        // No concurrent observation: the native thread-exit barrier precedes
        // reading both registration and same-thread RAII release results.
        if (report.stopped)
        {
            report.priority = worker.threadPriorityResult;
            report.highResolutionIdleWaits = worker.highResolutionIdleWaits;
        }
        report.after = SchedulingReport::NativePriority::read();
        report.priorityUnchanged = report.after.processClass == processPriority && report.after.threadPriority == callerPriority;
        return report;
    }
    class Fixture final : public EffectBase
    {
    public:
        Fixture(std::function<void()> editorCall, std::function<void()> stateCall, bool oversizedState = false)
            : editorCallback(std::move(editorCall)), stateCallback(std::move(stateCall)), oversized(oversizedState)
        { addParameter(new juce::AudioParameterFloat("value", "Value", 0.0f, 1.0f, .5f)); }
        const juce::String getName() const override { return "Shutdown reentry fixture"; }
        void prepareToPlay(double, int) override {}
        void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
        juce::AudioProcessorEditor* createEditor() override
        {
            getParameters()[0]->setValueNotifyingHost(.8f); editorCallback();
            return new juce::GenericAudioProcessorEditor(*this);
        }
        void getStateInformation(juce::MemoryBlock& block) override
        {
            stateCallback(); const float value = getParameters()[0]->getValue(); block.replaceAll(&value, sizeof(value));
            if (oversized) block.setSize(8 * 1024 * 1024 + 1);
        }
        void setStateInformation(const void*, int) override {}
    private:
        std::function<void()> editorCallback, stateCallback;
        bool oversized;
    };
    static bool reentrantShutdown(const juce::File& session, const juce::File& destination)
    {
        transport::Mapping audio; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraShutdown");
        if (!audio.open(name, true)) return false;
        DspWorker worker;
        if (worker.initialise(juce::String(name.c_str()), session, destination, false).isNotEmpty()) return false;
        InterlockedExchange(&audio.data->stop, 1);
        const auto deadline = GetTickCount64() + 3000;
        while (worker.isThreadRunning() && GetTickCount64() < deadline) Sleep(1);
        if (worker.isThreadRunning()) return false;
        // Graph fixture replacement happens only after actual run/process has
        // returned. Production service/finalizer and editors remain unchanged.
        int editorCalls = 0, stateCalls = 0; bool safe = true;
        worker.engine.lanes[0]->slots[0]->processor = std::make_unique<Fixture>([&]
        {
            ++editorCalls;
            safe &= worker.controls != nullptr && !worker.serviceMainThread() && worker.controls != nullptr && !worker.finalized;
        }, [&]
        {
            ++stateCalls; safe &= worker.controls == nullptr && !worker.serviceMainThread() && !worker.finalized;
        });
        control::Mapping client;
        if (!client.open(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            || !control::push(client.data->commands, control::Command{1, control::Op::editor, 0, 0, 1})) return false;
        const bool done = worker.serviceMainThread();
        juce::MemoryBlock saved;
        const auto result = juce::JSON::parse(destination);
        float value = 0;
        const bool decoded = hasSessionSlots(result)
            && saved.fromBase64Encoding(result["lanes"][0]["slots"][0]["state"].toString()) && saved.getSize() == sizeof(value);
        if (decoded) std::memcpy(&value, saved.getData(), sizeof(value));
        return safe && done && worker.serviceMainThread() && worker.exitCode() == 0 && editorCalls == 1 && stateCalls == 1
            && decoded && std::abs(value - .8f) < 1e-6;
    }
    static bool failedSave(const juce::File& session, const juce::File& destination)
    {
        transport::Mapping audio; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraFailedSave");
        if (!audio.open(name, true)) return false;
        DspWorker worker;
        if (worker.initialise(juce::String(name.c_str()), session, destination, false).isNotEmpty()) return false;
        InterlockedExchange(&audio.data->stop, 1); const auto deadline = GetTickCount64() + 3000;
        while (worker.isThreadRunning() && GetTickCount64() < deadline) Sleep(1);
        if (worker.isThreadRunning()) return false;
        worker.engine.lanes[0]->slots[0]->processor = std::make_unique<Fixture>([] {}, [] {}, true);
        return worker.serviceMainThread() && worker.exitCode() == 10 && transport::acquire(audio.data->ready) == 2
            && juce::String::fromUTF8(audio.data->initializationError).contains("8 MiB") && destination.getSize() == 0;
    }
    static bool routerFinish(const juce::File& executable, const juce::File& session, const juce::File& directory, bool audioFault = false)
    {
        const auto original = session.loadFileAsString();
        SystemRoute route; route.started = GetTickCount64(); route.configuration.runSeconds = 60;
        const auto status = directory.getChildFile(audioFault ? "fault-snapshot-route-status.json" : "snapshot-route-status.json");
        route.statusHandle = CreateFileW(status.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        route.sessionSnapshot = directory.getChildFile(audioFault ? "fault-snapshot-route-session.aura" : "snapshot-route-session.aura");
        if (route.statusHandle == INVALID_HANDLE_VALUE || !route.worker.launch(executable.getFullPathName().toWideCharPointer(),
            session.getFullPathName().toWideCharPointer(), transport::WorkerProcess::Kind::graph, 10000,
            route.sessionSnapshot.getFullPathName().toWideCharPointer())) return false;
        const auto deadline = GetTickCount64() + 10000;
        while (route.worker.poll().phase == transport::WorkerProcess::Phase::starting && GetTickCount64() < deadline) Sleep(1);
        if (route.worker.snapshot().phase != transport::WorkerProcess::Phase::ready) return false;
        if (audioFault)
        {
            HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, route.worker.snapshot().processId);
            WorkerControlClient client;
            const bool attached = child && client.attachVerified(route.worker.mappingName() + L"-Control",
                GetCurrentProcessId(), route.worker.snapshot().processId, child);
            if (child) CloseHandle(child);
            const auto telemetryDeadline = GetTickCount64() + 3000;
            while (attached && !client.current() && GetTickCount64() < telemetryDeadline) { client.poll(); Sleep(1); }
            if (!attached || !client.send({0, control::Op::gainDb, control::masterLane, 0, -17})) return false;
            const auto ackDeadline = GetTickCount64() + 3000;
            while (client.pendingCount() && GetTickCount64() < ackDeadline) { client.poll(); Sleep(1); }
            if (client.pendingCount() || client.snapshot().lanes[control::masterLane].gainDb != -17) return false;
            client.close();
            // Actual child, command acknowledgement, shutdown and snapshot;
            // only the stopped-backend/audio-fault receipt is synthetic. No WASAPI stream.
            route.everRunning = true; route.backendStopCompleted = true;
            route.audio.captureError = route.audio.renderError = route.audio.externalFault = E_FAIL;
            auto& fault = route.audio.captureFault;
            fault.stage = WasapiBackend::CaptureFaultStage::continuityRejected; fault.error = E_FAIL;
            fault.rejectReason = transport::CaptureContinuity::RejectReason::gapTooLarge;
            fault.hasPacket = fault.anchored = fault.forwardGapKnown = true;
            fault.expectedPosition = 324480; fault.position = 332879; fault.forwardGapFrames = 8399;
            fault.packetFrames = 480; fault.packetFlags = 1; fault.inputRate = 48000;
            route.latch(E_FAIL, "capture-fault"); route.finish();
            const auto result = route.status();
            return route.exitCode() == 1 && route.terminal() && !bool(result["sessionSnapshotSaved"])
                && bool(result["sessionSnapshotRecoverable"]) && int(result["workerExitCode"]) == 0
                && !bool(result["workerForced"]) && bool(result["workerRetainedProcessesExited"])
                && bool(result["workerJobSnapshotsComplete"])
                && double(juce::JSON::parse(route.sessionSnapshot)["master"]["gainDb"]) == -17
                && session.loadFileAsString() == original;
        }
        route.phase = SystemRoute::Phase::workerStarting;
        // Exercise production finish after an offline startup cancellation;
        // no backend/endpoint Initialise/Start is called in this harness.
        route.requestStop(); route.poll(); const auto result = route.status();
        return route.exitCode() == 0 && route.terminal() && bool(result["sessionSnapshotSaved"])
            && bool(result["workerCleanupComplete"]) && bool(result["workerExitCodeValid"]) && int(result["workerExitCode"]) == 0
            && !bool(result["workerForced"]) && juce::JSON::parse(route.sessionSnapshot).isObject();
    }
    static juce::var compressorFault(const juce::File& session)
    {
        auto* result=new juce::DynamicObject; juce::var report(result);
        transport::Mapping audio;const auto name=transport::WorkerProcess::uniqueLocalName(L"AuraCompressorFault");
        if(!audio.open(name,true))return report;
        DspWorker worker;if(worker.initialise(juce::String(name.c_str()),session,{},false).isNotEmpty())return report;
        const auto wait=[](auto predicate){const auto deadline=GetTickCount64()+3000;while(!predicate()){if(GetTickCount64()>=deadline)return false;Sleep(1);}return true;};
        const bool ready=wait([&]{return transport::acquire(audio.data->ready)==1&&worker.isThreadRunning();});
        const auto threadId=static_cast<DWORD>(reinterpret_cast<uintptr_t>(worker.getThreadId()));
        HANDLE thread=threadId?OpenThread(SYNCHRONIZE,FALSE,threadId):nullptr;
        transport::Packet input{},output{};input.sequence=1;input.count=transport::frames;
        for(auto& plane:input.audio)plane.fill(.125f);
        bool healthy=ready&&transport::push(audio.data->input,input)&&wait([&]{return transport::pop(audio.data->output,output);});
        healthy=healthy&&output.sequence==1&&output.count==input.count&&!output.flags;
        const float expected=float(.125*std::pow(10.,12./20.));
        for(const auto& plane:output.audio)for(float x:plane)healthy=healthy&&std::isfinite(x)&&std::abs(x-expected)<1e-6f;
        input.sequence=2;input.audio[1].back()=std::numeric_limits<float>::max()/2;
        const bool sent=healthy&&transport::push(audio.data->input,input);
        const bool stopped=sent&&worker.waitForThreadToExit(3000);
        const bool nativeExit=thread&&WaitForSingleObject(thread,3000)==WAIT_OBJECT_0;
        const bool rejected=stopped&&worker.exitCode()==9&&transport::acquire(audio.data->ready)==2;
        const bool unpublished=stopped&&!transport::pop(audio.data->output,output);
        const bool named=stopped&&worker.engine.pluginFailure()=="Stereo compressor audio processing failed.";
        if(!stopped){InterlockedExchange(&audio.data->stop,1);worker.signalThreadShouldExit();worker.waitForThreadToExit(3000);}
        const bool finalized=!worker.isThreadRunning()&&worker.serviceMainThread()&&worker.exitCode()==9;
        const bool namedAfter=finalized&&worker.engine.pluginFailure()=="Stereo compressor audio processing failed.";
        if(thread)CloseHandle(thread);
        result->setProperty("ready",ready);result->setProperty("healthyPcm",healthy);result->setProperty("faultSent",sent);
        result->setProperty("stopped",stopped);result->setProperty("nativeThreadExit",nativeExit);
        result->setProperty("failure9",rejected);result->setProperty("badBlockUnpublished",unpublished);
        result->setProperty("namedFailure",named&&namedAfter);result->setProperty("finalizedWithoutHealing",finalized);
        result->setProperty("nativeThreadId",juce::int64(threadId));result->setProperty("hardwareStreamsStarted",false);
        return report;
    }
    static bool lastClapParameter(const juce::File& session, const juce::File& destination)
    {
        transport::Mapping audio; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraPendingState");
        if (!audio.open(name, true)) return false;
        DspWorker worker;
        if (worker.initialise(juce::String(name.c_str()), session, destination, false).isNotEmpty()) return false;
        InterlockedExchange(&audio.data->stop, 1); const auto deadline = GetTickCount64() + 3000;
        while (worker.isThreadRunning() && GetTickCount64() < deadline) Sleep(1);
        if (worker.isThreadRunning()) return false;
        // Same parameter API used by the generic editor: queue an edit after
        // the last DSP block, so no later process() can flush it for saving.
        auto& parameters = worker.engine.lanes[0]->slots[0]->processor->getParameters();
        if (parameters.isEmpty()) return false;
        parameters[0]->setValueNotifyingHost(.8f); // Fixture gain 0..2 => 1.6.
        if (!worker.serviceMainThread() || worker.exitCode()) return false;
        juce::MemoryBlock bytes; double value = 0;
        const auto savedDocument = juce::JSON::parse(destination);
        if (!hasSessionSlots(savedDocument)) return false;
        const auto state = savedDocument["lanes"][0]["slots"][0]["state"].toString();
        if (!bytes.fromBase64Encoding(state) || bytes.getSize() != sizeof(value)) return false;
        std::memcpy(&value, bytes.getData(), sizeof(value));
        return std::abs(value - 1.6) < 1e-6;
    }
};
class ReentrantEditorFixture final : public EffectBase
{
public:
    explicit ReentrantEditorFixture(std::function<void()> reenter) : callback(std::move(reenter))
    { addParameter(new juce::AudioParameterFloat("gain", "Gain", 0.0f, 1.0f, .5f)); }
    const juce::String getName() const override { return "Reentrant editor fixture"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    juce::AudioProcessorEditor* createEditor() override
    { callback(); return new juce::GenericAudioProcessorEditor(*this); }
private:
    std::function<void()> callback;
};
juce::var runCaptureFaultShutdownCheck(const juce::File& executable, const juce::File& session, const juce::File& evidence)
{
    auto* report = new juce::DynamicObject; juce::var result(report);
    report->setProperty("count", 1); report->setProperty("failed", 1);
    report->setProperty("streamsStarted", false);
    report->setProperty("scope", "Actual isolated DSP child and acknowledged MASTER/state/exit; released backend and rejected-gap receipt are synthetic. No physical fault timing or audio-quality qualification.");
    if (!session.existsAsFile() || session.getSize() > 32 * 1024 * 1024
        || evidence.exists() || evidence.createDirectory().failed()) return result;
    const auto before = session.loadFileAsString();
    const bool passed = WorkerShutdownTests::routerFinish(executable, session, evidence, true)
        && session.loadFileAsString() == before;
    report->setProperty("session", session.getFullPathName());
    report->setProperty("failed", passed ? 0 : 1);
    return result;
}
juce::var runWorkerControlIntegrationTests(const juce::File& executable, const juce::File& evidence)
{
    juce::Array<juce::var> cases, lifecycle, failedCases, schedulingDiagnostics; int failures = 0;
    juce::var loudnessDiagnostics, compressorDiagnostics;
    auto observeLifecycle = [&](const char* machine, const char* stage, transport::WorkerProcess& worker,
        WorkerControlClient& client, HANDLE exactProcess, uint64_t started, const juce::File& saved, uint32_t lane = 0)
    {
        const auto& s = worker.snapshot();
        auto* item = new juce::DynamicObject();
        item->setProperty("machine", machine); item->setProperty("stage", stage);
        item->setProperty("elapsedMs", juce::int64(GetTickCount64() - started));
        item->setProperty("workerPid", juce::int64(s.processId)); item->setProperty("phase", int(s.phase));
        item->setProperty("winError", juce::int64(s.winError)); item->setProperty("cleanupError", juce::int64(s.cleanupError));
        item->setProperty("forced", s.forced); item->setProperty("exitCodeValid", s.exitCodeValid);
        item->setProperty("exitCode", juce::int64(s.exitCode)); item->setProperty("cleanupComplete", s.cleanupComplete);
        item->setProperty("jobSnapshotsComplete", s.jobSnapshotsComplete);
        item->setProperty("retainedProcessesExited", s.retainedProcessesExited);
        item->setProperty("initializationError", juce::String::fromUTF8(s.initializationError.c_str()));
        item->setProperty("pendingCount", int(client.pendingCount())); item->setProperty("controlError", client.lastError());
        item->setProperty("controlRevision", juce::String(client.snapshot().revision));
        item->setProperty("editorFlags", int(client.snapshot().lanes[lane].slots[0].flags));
        const DWORD wait = exactProcess ? WaitForSingleObject(exactProcess, 0) : WAIT_FAILED;
        const DWORD waitError = exactProcess && wait == WAIT_FAILED ? GetLastError() : exactProcess ? ERROR_SUCCESS : ERROR_INVALID_HANDLE;
        item->setProperty("exactWait", juce::int64(wait)); item->setProperty("exactWaitError", juce::int64(waitError));
        DWORD code = 0; const bool codeValid = exactProcess && GetExitCodeProcess(exactProcess, &code);
        item->setProperty("exactCodeValid", codeValid); item->setProperty("exactCode", juce::int64(code));
        item->setProperty("savedPath", saved.getFullPathName());
        item->setProperty("savedBytes", saved.existsAsFile() ? saved.getSize() : juce::int64(-1));
        lifecycle.add(juce::var(item));
        return item;
    };
    auto check = [&](const char* name, bool passed)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        const juce::var entry(item); cases.add(entry); failures += !passed;
        if (!passed) failedCases.add(entry);
        auto* progress = new juce::DynamicObject(); progress->setProperty("name", name);
        progress->setProperty("index", cases.size()); progress->setProperty("failed", failures);
        progress->setProperty("failedCases", juce::var(failedCases));
        if (!lifecycle.isEmpty()) progress->setProperty("lastLifecycle", lifecycle.getLast());
        if (!schedulingDiagnostics.isEmpty()) progress->setProperty("scheduling", juce::var(schedulingDiagnostics));
        if (loudnessDiagnostics.isObject()) progress->setProperty("loudness", loudnessDiagnostics);
        (void)evidence.getChildFile("last-check.json").replaceWithText(juce::JSON::toString(juce::var(progress)));
    };
    auto await = [](auto predicate, DWORD budget = 3000)
    {
        const auto deadline = GetTickCount64() + budget;
        while (!predicate()) { if (GetTickCount64() >= deadline) return false; Sleep(1); }
        return true; // Synthetic harness only; production callbacks never wait.
    };
    const auto directory = evidence.getChildFile("worker-control-" + juce::Uuid().toString()); directory.createDirectory();
    {
        PluginLibrary library; ProcessGraph graph; graph.protection=false;
        auto slot=library.builtin("stereo-compressor");
        auto* compressor=slot?dynamic_cast<CompressorProcessor*>(slot->processor.get()):nullptr;
        if(compressor){compressor->setParameterPlain("ratio",1);compressor->setParameterPlain("makeupDb",12);}
        if(slot)graph.lanes[0]->slots.push_back(std::move(slot));
        juce::String error;const auto scene=graph.session(&error);
        const auto file=directory.getChildFile("compressor-fault.aura");
        const bool configured=compressor&&error.isEmpty()&&file.replaceWithText(juce::JSON::toString(scene));
        check("Compressor worker fault scene preserves real finite-overflow targets",configured);
        if(configured)compressorDiagnostics=WorkerShutdownTests::compressorFault(file);
        check("Compressor worker processes valid PCM before injected numeric failure",bool(compressorDiagnostics["ready"])&&bool(compressorDiagnostics["healthyPcm"]));
        check("Compressor worker fails with original code9 and observes native thread exit",bool(compressorDiagnostics["faultSent"])
            &&bool(compressorDiagnostics["stopped"])&&bool(compressorDiagnostics["nativeThreadExit"])&&bool(compressorDiagnostics["failure9"]));
        check("Compressor worker never publishes the rejected audio block",bool(compressorDiagnostics["badBlockUnpublished"]));
        check("Compressor worker retains named failure through main-owner finalization",bool(compressorDiagnostics["namedFailure"])
            &&bool(compressorDiagnostics["finalizedWithoutHealing"]));
    }
    #if defined(AURA_STATE_VST3_PATH)
    {
        const juce::File fixture(AURA_STATE_VST3_PATH);
        juce::DynamicLibrary module;
        const bool opened = module.open(fixture.getFullPathName());
        const auto restart = reinterpret_cast<WorkerShutdownTests::VstRestart>(module.getFunction("AuraVst3StateRestart"));
        const auto lifecycle = reinterpret_cast<WorkerShutdownTests::VstCounter>(module.getFunction("AuraVst3LifecycleCounter"));
        const auto counter = reinterpret_cast<WorkerShutdownTests::VstCounter>(module.getFunction("AuraVst3StateCounter"));
        const auto setGain = reinterpret_cast<int (*)(float)>(module.getFunction("AuraVst3StateSetGain"));
        const auto parameterMode = reinterpret_cast<void (*)(int)>(module.getFunction("AuraVst3RestartParameterMode"));
        const auto prepareRestart = reinterpret_cast<void (*)(int32_t, int)>(module.getFunction("AuraVst3PrepareRestart"));
        const auto requestLatency = reinterpret_cast<int (*)(uint32_t)>(module.getFunction("AuraVst3RequestLatency"));
        const bool exports = opened && restart && lifecycle && counter && setGain && parameterMode;
        check("VST3 restart fixture exposes separate controller and original state exports", exports);
        if (exports)
        {
            PluginLibrary library; const auto descriptions = library.scan(fixture);
            parameterMode(1); // Default fixture behaviour used by original tests remains unchanged.
            auto create = [&]() -> std::unique_ptr<Slot>
            { return descriptions.isEmpty() ? nullptr : library.create(descriptions[0], 48000, transport::frames, fixture.getFullPathName()); };
            check("VST3 fixture exposes activation-committed latency request", requestLatency != nullptr);
            for (const auto& [connected, flags] : {std::pair{false, 8}, std::pair{false, 8 | 2}, std::pair{true, 8}})
            {
                ProcessGraph graph;
                graph.protection = false;
                auto slot = create();
                const auto id = slot ? slot->instanceId : juce::String();
                if (slot) graph.lanes[0]->slots.push_back(std::move(slot));
                const std::vector<ProcessGraph::RouteConnection> routes = connected
                    ? std::vector<ProcessGraph::RouteConnection>{{"INPUT", 0, id, 0, 0}, {"INPUT", 1, id, 1, 0},
                        {id, 0, "OUTPUT", 0, 0}, {id, 1, "OUTPUT", 1, 0}}
                    : std::vector<ProcessGraph::RouteConnection>{{"INPUT", 0, "OUTPUT", 0, 0}, {"INPUT", 1, "OUTPUT", 1, 0}};
                const bool ready = id.isNotEmpty() && graph.setRoutingConnections(routes).isEmpty()
                    && graph.prepare(48000, transport::frames).isEmpty();
                const auto active = lifecycle(1);
                const bool posted = ready && requestLatency && requestLatency(17) && restart(flags);
                if (!connected && flags == 8)
                {
                    juce::AudioBuffer<float> input(2, transport::frames), output(2, transport::frames);
                    input.clear(); output.clear();
                    input.setSample(0, 47, .125f);
                    input.setSample(1, 121, -.25f);
                    const bool continues = posted && !graph.repreparePending() && !graph.needsReprepare();
                    if (continues)
                        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, transport::frames);
                    const auto matchesInput = [&](int channel)
                    {
                        const auto* samples = input.getReadPointer(channel);
                        return std::equal(samples, samples + transport::frames, output.getReadPointer(channel));
                    };
                    check("VST3 parked latency request preserves exact direct PCM without reactivation",
                        continues && graph.pdcLatency == 0 && lifecycle(1) == active
                        && matchesInput(0) && matchesInput(1));
                    graph.release();
                    check("VST3 parked latency request still requires a fresh instance for stopped preparation",
                        posted && graph.prepare(48000, transport::frames).contains("fresh plugin instance"));
                }
                else
                {
                    check(connected ? "VST3 routed latency request still requires stopped reactivation"
                                    : "VST3 parked latency and I/O request still requires stopped rebuild",
                        posted && graph.repreparePending() && graph.needsReprepare() && lifecycle(1) == active);
                }
                graph.release();
            }
            const auto reportLatency=reinterpret_cast<int (*)(uint32_t)>(module.getFunction("AuraVst3ReportLatency"));
            check("VST3 fixture exposes unsigned latency metadata admission",reportLatency!=nullptr);
            for(const uint32_t samples:{uint32_t(ProcessGraph::maxLatency+1),uint32_t(0x7fffffff),uint32_t(0x80000000),uint32_t(0xffffffff)})
            {
                ProcessGraph bounded;auto slot=create();
                const bool set=slot && reportLatency && reportLatency(samples)==1;
                if(slot)bounded.lanes[0]->slots.push_back(std::move(slot));
                const auto processed=counter(4);
                const auto error=set?bounded.prepare(48000,transport::frames):juce::String("fixture unavailable");
                juce::AudioBuffer<float> input(2,transport::frames),output(2,transport::frames);
                for(int channel=0;channel<2;++channel)for(int frame=0;frame<transport::frames;++frame)input.setSample(channel,frame,.2f);
                bounded.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,transport::frames);
                const auto label="VST3 oversized unsigned latency rejected before PCM "+juce::String(juce::int64(samples));
                check(label.toRawUTF8(),
                    set && error.contains("latency exceeds the safe PDC limit") && counter(4)==processed && output.getMagnitude(0,transport::frames)==0);
                bounded.release();
            }
            for (const int scenario : {0, 1, 2, 3})
            {
                struct PrepareRestartReset
                {
                    void (*mode)(int32_t, int);
                    ~PrepareRestartReset() { if (mode) mode(0, 0); }
                } reset{prepareRestart};
                ProcessGraph graph; graph.protection = false; auto slot = create();
                const bool created = slot && slot->processor;
                if (created) graph.lanes[0]->slots.push_back(std::move(slot));
                const auto setups = lifecycle(0), active = lifecycle(1), processing = lifecycle(3);
                const auto values = lifecycle(9), titles = lifecycle(10);
                const bool latencyRequested = scenario != 3 || (requestLatency && requestLatency(17));
                if (prepareRestart) prepareRestart((scenario == 3 ? 8 : scenario == 2 ? 1 : 2) | 4 | 16,
                    scenario == 1 ? -1 : 1);
                const auto began = GetTickCount64();
                const auto error = created && prepareRestart ? graph.prepare(48000, transport::frames) : "Fixture unavailable";
                const bool bounded = GetTickCount64() - began < 3000;
                if (prepareRestart) prepareRestart(0, 0);
                const bool pending = graph.repreparePending();
                juce::AudioBuffer<float> input(2, transport::frames), output(2, transport::frames);
                for (int channel = 0; channel < 2; ++channel)
                    for (int frame = 0; frame < transport::frames; ++frame) input.setSample(channel, frame, .2f);
                graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, transport::frames);
                bool pcm = true;
                for (int channel = 0; channel < 2; ++channel)
                    for (int frame = 0; frame < transport::frames; ++frame)
                    {
                        const float expected = scenario == 0 || (scenario == 3 && frame >= 17) ? .1f : 0.f;
                        pcm &= std::isfinite(output.getSample(channel, frame)) && std::abs(output.getSample(channel, frame) - expected) < 2e-6f;
                    }
                if (scenario == 0)
                    check("VST3 one synchronous setup I/O restart completes standard preparation and actual graph PCM",
                        created && bounded && error.isEmpty() && !pending && lifecycle(0) == setups + 2
                        && lifecycle(9) > values && lifecycle(10) > titles && pcm);
                else if (scenario == 1)
                    check("VST3 persistent setup I/O fails after one follow-up while retaining both combined notifications",
                        created && bounded && error.contains("fresh plugin instance") && pending && lifecycle(0) == setups + 2
                        && lifecycle(9) >= values + 2 && lifecycle(10) >= titles + 2 && pcm);
                else if (scenario == 2)
                    check("VST3 initial setup reload requires fresh instance without same-instance reset or processing",
                        created && bounded && error.contains("fresh plugin instance") && pending && lifecycle(0) == setups + 1
                        && lifecycle(1) == active + 1 && lifecycle(3) == processing + 1
                        && lifecycle(9) > values && lifecycle(10) > titles && pcm);
                else
                    check("VST3 initial setup latency notification settles to activated delay and graph PDC",
                        created && latencyRequested && bounded && error.isEmpty() && !pending
                        && lifecycle(0) == setups + 1 && graph.pdcLatency == 17
                        && graph.lanes[0]->slots[0]->processor->getLatencySamples() == 17
                        && lifecycle(9) > values && lifecycle(10) > titles && pcm);
                graph.release();
            }
            {
                auto slot = create(); auto* plugin = slot ? dynamic_cast<juce::AudioPluginInstance*>(slot->processor.get()) : nullptr;
                bool legacy = plugin && plugin->getVST3Client();
                if (legacy)
                {
                    plugin->prepareToPlay(48000, transport::frames);
                    const auto setups = lifecycle(0), stops = lifecycle(4);
                    legacy = restart(2) && lifecycle(0) > setups && restart(1) && lifecycle(4) > stops
                        && !plugin->getVST3Client()->componentRestartPending();
                }
                check("VST3 without opt-in retains JUCE I/O preparation and reload reset", legacy);
                bool queued = false;
                if (plugin && plugin->getVST3Client())
                {
                    std::array<uint64_t, 5> before{};
                    for (int i = 0; i < 5; ++i) before[size_t(i)] = lifecycle(i);
                    std::thread request([&] { queued = restart(3 | 4 | 16) != 0; }); request.join();
                    plugin->getVST3Client()->deferComponentRestarts();
                    const auto values = lifecycle(9), titles = lifecycle(10);
                    queued &= restart(128) && plugin->getVST3Client()->componentRestartPending()
                        && lifecycle(9) > values && lifecycle(10) > titles;
                    for (int i = 0; i < 5; ++i) queued &= lifecycle(i) == before[size_t(i)];
                }
                check("queued pre-opt-in VST3 callback defers lifecycle and retains combined bookkeeping", queued);
                if (plugin) plugin->releaseResources();
            }
            const auto session = directory.getChildFile("vst3-restart.aura");
            bool saved = false;
            {
                ProcessGraph graph; graph.protection = false; auto slot = create();
                bool stoppedIo = false;
                if (slot)
                {
                    slot->processor->prepareToPlay(48000, transport::frames);
                    // Trigger after prepare returns: JUCE holds processMutex
                    // inside prepare, so a synchronous nested I/O callback there
                    // would exercise its existing reentrancy deadlock instead.
                    stoppedIo = restart(2) != 0;
                }
                if (slot) graph.lanes[0]->slots.push_back(std::move(slot));
                const bool prepared = stoppedIo && graph.prepare(48000, transport::frames).isEmpty()
                    && !graph.repreparePending();
                check("VST3 legal stereo I/O notification after stopped prepare starts normally", prepared);
                graph.release();
                juce::String error; const auto document = graph.session(&error);
                saved = prepared && error.isEmpty() && session.replaceWithText(juce::JSON::toString(document));
            }
            check("VST3 restart test saves original opaque producer state", saved);
            for (const int flags : {2, 1, 3 | 4 | 16})
            {
                const bool combined = flags == (3 | 4 | 16);
                const auto result = saved ? WorkerShutdownTests::vstRestart(session,
                    directory.getChildFile("vst3-restart-" + juce::String(flags) + ".aura"), flags, combined,
                    restart, lifecycle, counter, setGain) : WorkerShutdownTests::VstRestartReport{};
                const auto label = flags == 2 ? "I/O" : flags == 1 ? "reload" : "combined off-thread";
                const auto checkRestart = [&](const char* name, bool passed)
                { const auto text = juce::String("VST3 ") + label + " " + name; check(text.toRawUTF8(), passed); };
                checkRestart("worker processes baseline PCM and preserves ordinary parameter/title restart", result.ready && result.pcm && result.normalFlags);
                checkRestart("request immediately latches sticky graph preparation requirement", result.latched);
                checkRestart("idle worker exits natively with exit9 before another process or provider lifecycle", result.stopped && result.lifecycleDeferred && result.noFurtherProcess);
                checkRestart("callback preserves combined parameter values and titles without provider restart", result.bookkeeping);
                checkRestart("stopped state snapshot and checked reprepare receipt preserve last gain", result.snapshot);
                checkRestart("same-instance prepare cannot acknowledge requested lifecycle", result.sameInstanceRejected);
                checkRestart("fresh worker constructs new component/controller and restores exact state and PCM", result.freshInstance && result.freshPcm && result.freshState);
            }
            for (const bool offThread : {false, true})
            {
                const auto result = saved && requestLatency ? WorkerShutdownTests::vstRestart(session,
                    directory.getChildFile(offThread ? "vst3-latency-off-thread.aura" : "vst3-latency-main-thread.aura"),
                    8 | 4 | 16, offThread, restart, lifecycle, counter, setGain, requestLatency)
                    : WorkerShutdownTests::VstRestartReport{};
                const auto checkLatency = [&](const char* name, bool passed)
                {
                    const auto label = juce::String(offThread ? "VST3 off-thread latency " : "VST3 main-thread latency ") + name;
                    check(label.toRawUTF8(), passed);
                };
                checkLatency("starts with zero-delay PCM and retains old latency until activation",
                    result.ready && result.pcm && result.normalFlags && result.oldLatencyRetained);
                checkLatency("request immediately latches without a changed getLatencySamples value", result.latched);
                checkLatency("idle worker exits9 before further processing or provider lifecycle",
                    result.stopped && result.lifecycleDeferred && result.noFurtherProcess);
                checkLatency("combined parameter/title notifications remain handled", result.bookkeeping);
                checkLatency("checked reprepare receipt retains requested delay and gain state", result.snapshot);
                checkLatency("same instance cannot acknowledge pending request", result.sameInstanceRejected);
                checkLatency("fresh activation restores delay17 with matching PDC actual PCM and saved state",
                    result.freshInstance && result.freshLatency && result.freshPcm && result.freshState);
                auto* diagnostic = cases.getReference(cases.size()-1).getDynamicObject();
                diagnostic->setProperty("freshInstance",result.freshInstance); diagnostic->setProperty("freshLatency",result.freshLatency);
                diagnostic->setProperty("freshPcm",result.freshPcm); diagnostic->setProperty("freshState",result.freshState);
                diagnostic->setProperty("freshError",result.freshError); diagnostic->setProperty("pdc",result.freshPdc);
                diagnostic->setProperty("pluginLatency",result.freshPluginLatency); diagnostic->setProperty("firstMismatch",result.firstMismatch);
                diagnostic->setProperty("observed",result.observedMismatch); diagnostic->setProperty("expected",result.expectedMismatch);
            }
            parameterMode(0);
            check("VST3 restart fixtures reclaim every component and controller", counter(5) == 0 && lifecycle(11) == 0);
        }
    }
    #endif
    auto configureIr = [](ProcessGraph& graph)
    {
        PluginLibrary fixtureLibrary; auto slot = fixtureLibrary.builtin("matrix-ir");
        auto* processor = slot ? dynamic_cast<MatrixIrProcessor*>(slot->processor.get()) : nullptr;
        IrAsset original; original.sourceRate = 48000;
        original.metadata = {"Read-only worker editor fixture", "Synthetic diagonal impulse", "Test fixture"};
        for (auto& path : original.matrix) path.resize(8);
        original.matrix[0][0] = .5f; original.matrix[3][0] = .25f;
        std::string diagnostic;
        if (!processor || !processor->setOriginalAsset(original, diagnostic)) return false;
        graph.protection = false; graph.rate = 48000; graph.blockSize = transport::frames;
        graph.lanes[0]->slots.push_back(std::move(slot)); return true;
    };
    {
        const auto file = directory.getChildFile("fresh-test.aura"); SessionSnapshot destination;
        check("fresh snapshot destination reserves without overwrite", destination.reserve(file).isEmpty());
        HANDLE reader = CreateFileW(file.getFullPathName().toWideCharPointer(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, 0, nullptr);
        check("incomplete snapshot cannot be read while worker owns writer", reader == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);
        if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader);
        auto* state = new juce::DynamicObject(); state->setProperty("schema", 1);
        check("fresh snapshot writes flushes and closes actual file", destination.write(juce::var(state)).isEmpty() && juce::JSON::parse(file).isObject());
        const auto before = file.loadFileAsString(); SessionSnapshot collision;
        check("existing snapshot is never overwritten", collision.reserve(file).isNotEmpty() && file.loadFileAsString() == before);
        SessionSnapshot badPath;
        check("missing snapshot parent is rejected", badPath.reserve(directory.getChildFile("missing/child.aura")).isNotEmpty());
        const auto invalid = directory.getChildFile("invalid.aura"); SessionSnapshot invalidState;
        check("invalid snapshot state is not published", invalidState.reserve(invalid).isEmpty()
            && invalidState.write(juce::var()).isNotEmpty() && invalid.getSize() == 0);
    }
    {
        ProcessGraph graph; WorkerControlBridge bridge(graph); bool nested = false;
        auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<ReentrantEditorFixture>([&] { nested = true; bridge.poll(); });
        graph.lanes[0]->slots.push_back(std::move(slot));
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraControlReentrant"); control::Mapping clientChannel;
        const bool setup = graph.prepare(48000, 256).isEmpty() && bridge.initialise(name, GetCurrentProcessId())
            && clientChannel.open(name, GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess());
        check("editor reentry test uses actual production bridge and mapping", setup);
        if (setup)
        {
            const bool queued = control::push(clientChannel.data->commands, control::Command{1, control::Op::editor, 0, 0, 1})
                && control::push(clientChannel.data->commands, control::Command{2, control::Op::gainDb, 0, 0, -6});
            check("an editor wake sees an existing open without consuming it",
                queued && bridge.editorOpenWaiting() && bridge.editorOpenWaiting());
            bridge.poll(); std::vector<control::Reply> acknowledgements; control::Reply reply{};
            while (control::pop(clientChannel.data->replies, reply)) if (reply.sequence) acknowledgements.push_back(reply);
            check("nested editor callback cannot reorder command acknowledgements", queued && nested && acknowledgements.size() == 2
                && acknowledgements[0].sequence == 1 && !acknowledgements[0].error && acknowledgements[0].state.lanes[0].gainDb == 0
                && acknowledgements[1].sequence == 2 && !acknowledgements[1].error && acknowledgements[1].state.lanes[0].gainDb == -6
                && graph.lanes[0]->gainDb.load() == -6);
            const bool idle = !bridge.editorOpenWaiting();
            const bool closed = control::push(clientChannel.data->commands, control::Command{3, control::Op::editor, 0, 0, 0});
            check("an idle worker or pending close ignores an editor wake", idle && closed && !bridge.editorOpenWaiting());
            bridge.poll(); while (control::pop(clientChannel.data->replies, reply)) {}
            check("production worker bridge unbinds deleted native editor", closed && graph.lanes[0]->slots[0]->processor->getActiveEditor() == nullptr);
            nested = false;
            const bool reopened = control::push(clientChannel.data->commands, control::Command{4, control::Op::editor, 0, 0, 1});
            bridge.poll(); while (control::pop(clientChannel.data->replies, reply)) {}
            check("production worker bridge recreates native editor instead of generic fallback", reopened && nested
                && graph.lanes[0]->slots[0]->processor->getActiveEditor() != nullptr);
        }
    }
    for (const bool custom : {false, true})
    {
        const auto checkIr = [&](const char* name, bool passed) {
            const auto label = juce::String(name) + (custom ? " (nondefault MIX/TRIM)" : "");
            check(label.toRawUTF8(), passed);
        };
        ProcessGraph graph; bool configured = configureIr(graph);
        auto* ir = configured ? dynamic_cast<MatrixIrProcessor*>(graph.lanes[0]->slots[0]->processor.get()) : nullptr;
        if (custom) configured = ir && ir->setParameterPlain("mix",37.5f) && ir->setParameterPlain("trim",-3.25f);
        WorkerControlBridge bridge(graph); control::Mapping clientChannel;
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraIrEditorBridge");
        const bool connected = configured && graph.prepare(48000, transport::frames).isEmpty()
            && bridge.initialise(name, GetCurrentProcessId())
            && clientChannel.open(name, GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess());
        checkIr("matrix-ir production editor bridge and actual mapping prepare", connected);
        auto* processor = configured ? graph.lanes[0]->slots[0]->processor.get() : nullptr;
        juce::String captureError; const auto before = graph.session(&captureError);
        const bool captured = before.isObject() && captureError.isEmpty();
        uint64_t sequence = 0;
        auto editorCommand = [&](bool visible)
        {
            if (!connected || !control::push(clientChannel.data->commands,
                control::Command{++sequence, control::Op::editor, 0, 0, visible ? 1. : 0.})) return false;
            bridge.poll(); control::Reply reply{}; bool acknowledged = false;
            while (control::pop(clientChannel.data->replies, reply))
                if (reply.sequence == sequence) acknowledged = !reply.error
                    && bool(reply.state.lanes[0].slots[0].flags & 4) == visible;
            return acknowledged;
        };
        checkIr("matrix-ir bridge opens concrete native editor without generic fallback", editorCommand(true)
            && dynamic_cast<MatrixIrEditor*>(processor->getActiveEditor()) != nullptr
            && dynamic_cast<juce::GenericAudioProcessorEditor*>(processor->getActiveEditor()) == nullptr);
        checkIr("matrix-ir bridge close unbinds destroyed active editor", editorCommand(false)
            && processor->getActiveEditor() == nullptr);
        checkIr("matrix-ir bridge reopens concrete native editor", editorCommand(true)
            && dynamic_cast<MatrixIrEditor*>(processor->getActiveEditor()) != nullptr);
        const bool closed = editorCommand(false);
        captureError.clear(); const auto after = graph.session(&captureError);
        checkIr("matrix-ir bridge editor lifecycle preserves exact AIR and graph parameters", closed && captured
            && processor->getActiveEditor() == nullptr && processor->getParameters().size() == 2 && ir
            && ir->wetMixPercent() == (custom ? 37.5f : 100.f) && ir->outputTrimDb() == (custom ? -3.25f : 0.f)
            && captureError.isEmpty() && juce::JSON::toString(after) == juce::JSON::toString(before));
    }
    PluginLibrary library; ProcessGraph setup; setup.protection = false;
    for (const bool embedded : {false, true})
    {
        juce::Component parent;
        NativeAuthoringHost host;
        ProcessGraph graph;
        graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        auto& effect = *static_cast<Builtin*>(graph.lanes[0]->slots[0]->processor.get());
        WorkerControlBridge bridge(graph);
        WorkerControlClient client;
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraNativeNumberSave");
        const auto pid = GetCurrentProcessId();
        bool connected = graph.prepare(48000, transport::frames).isEmpty() && bridge.initialise(name, pid)
            && client.attachVerified(name, pid, pid, GetCurrentProcess());
        bridge.poll(); client.poll();
        if (connected && embedded)
        {
            parent.setSize(720, 480); parent.addToDesktop(0);
            connected = host.create(parent) && client.bindEditorHost(host.editorDescription());
            if (connected) host.place(parent, parent.getLocalBounds());
        }
        bridge.poll(); client.poll();
        const bool opened = connected && client.send({0, control::Op::editor, 0, 0, 1});
        bridge.poll(); client.poll();
        const auto findNumber = [](auto&& self, juce::Component& component) -> juce::Slider*
        {
            if (auto* slider = dynamic_cast<juce::Slider*>(&component);
                slider && bool(slider->getProperties()["auraNativeControlText"])) return slider;
            for (auto* child : component.getChildren())
                if (auto* found = self(self, *child)) return found;
            return nullptr;
        };
        auto* editor = opened ? effect.getActiveEditor() : nullptr;
        auto* number = editor ? findNumber(findNumber, *editor) : nullptr;
        juce::TextEditor* entry = nullptr;
        if (number)
        {
            number->showTextBox();
            for (auto* child : number->getChildren())
                if (auto* label = dynamic_cast<juce::Label*>(child); label && label->getCurrentTextEditor())
                    entry = label->getCurrentTextEditor();
            if (entry) entry->setText("-8.5 dB", false);
        }
        const bool uncommitted = entry && std::abs(effect.amount->get()) < .001f;
        juce::var frozen;
        bridge.setSaveHandler([&](uint64_t) { frozen = graph.session(); return ERROR_SUCCESS; }, {});
        const bool requested = uncommitted && client.requestSave();
        bridge.poll(); client.poll();
        ProcessGraph restored;
        const bool reloaded = frozen.isObject() && restored.loadSession(frozen, library).isEmpty();
        check(embedded ? "embedded native editor commits a typed value before worker capture"
                       : "floating native editor commits a typed value before worker capture",
            requested && client.saveResult().phase == WorkerControlClient::SavePhase::succeeded && reloaded
            && std::abs(static_cast<Builtin*>(restored.lanes[0]->slots[0]->processor.get())->amount->get() + 8.5f) < .001f);
        if (embedded)
        {
            // The live add action closes this panel before the rack snapshot.
            // Do not depend on a particular native focus transition or Enter.
            auto* mounted = effect.getActiveEditor();
            auto* input = mounted ? findNumber(findNumber, *mounted) : nullptr;
            bool typed = false;
            if (input)
            {
                input->showTextBox();
                for (auto* child : input->getChildren())
                    if (auto* label = dynamic_cast<juce::Label*>(child))
                        if (auto* field = label->getCurrentTextEditor())
                        { field->setText("-11.5 dB", false); typed = true; break; }
            }
            const bool closing = typed && std::abs(effect.amount->get() + 8.5f) < .001f
                && client.send({0, control::Op::editor, 0, 0, 0});
            bridge.poll(); client.poll();
            frozen = juce::var();
            const bool saved = closing && !effect.getActiveEditor() && !client.snapshot().editor.hwnd && client.requestSave();
            bridge.poll(); client.poll();
            const bool recalled = saved && frozen.isObject() && restored.loadSession(frozen, library).isEmpty();
            check("closing an embedded editor before a rack change retains its last typed number",
                recalled && std::abs(static_cast<Builtin*>(restored.lanes[0]->slots[0]->processor.get())->amount->get() + 11.5f) < .001f);
        }
    }
    auto trim = library.builtin("Trim"); *static_cast<Builtin*>(trim->processor.get())->amount = -6.020599913f;
    // The JUCE parameter snaps this requested dB value to its declared step.
    // Reference the saved parameter, not an assumed exactly-0.5 gain.
    const float trimDb = static_cast<Builtin*>(trim->processor.get())->amount->get();
    const float wetLevel = .2f * static_cast<float>(std::pow(10.0, double(trimDb) / 20.0));
    setup.lanes[0]->slots.push_back(std::move(trim)); setup.addLane(); setup.lanes[1]->name = "PARALLEL";
    setup.lanes[1]->mute = true;
    // These are actual user-visible mixer strips, not the implicit chain buses
    // hidden by the cabinet projection. Exercise their native gain/pan controls.
    for (auto& lane : setup.lanes)
    {
        lane->sessionRecord = juce::var(new juce::DynamicObject());
        lane->sessionRecord.getDynamicObject()->setProperty("cabinetVisible", true);
    }
    juce::String error; const auto session = directory.getChildFile("mixer.aura");
    check("save deterministic two-lane worker graph", session.replaceWithText(juce::JSON::toString(setup.session(&error))) && error.isEmpty());
    const auto originalContent = session.loadFileAsString();
    for (const bool malformed : {false, true})
    {
        const auto scheduling = WorkerShutdownTests::scheduling(session, wetLevel, malformed);
        auto* observation = new juce::DynamicObject; observation->setProperty("malformed", malformed);
        observation->setProperty("before", scheduling.before.json()); observation->setProperty("after", scheduling.after.json());
        observation->setProperty("priorityUnchanged", scheduling.priorityUnchanged);
        observation->setProperty("workerThreadId", juce::int64(scheduling.priority.threadId));
        observation->setProperty("registered", scheduling.priority.registered); observation->setProperty("reverted", scheduling.priority.reverted);
        observation->setProperty("registrationError", juce::int64(scheduling.priority.registrationError));
        observation->setProperty("revertError", juce::int64(scheduling.priority.revertError));
        schedulingDiagnostics.add(juce::var(observation));
        check(malformed ? "MMCSS worker malformed packet reaches actual failure exit" : "MMCSS worker processes actual PCM before normal exit",
            scheduling.ready && scheduling.processed && scheduling.stopped);
        check(malformed ? "MMCSS worker failure unwinds successful same-thread registration" : "MMCSS worker normal exit releases successful same-thread registration",
            scheduling.stopped && scheduling.priority.registered && scheduling.priority.reverted
            && scheduling.priority.registrationError == ERROR_SUCCESS && scheduling.priority.revertError == ERROR_SUCCESS
            && scheduling.priority.threadId != 0 && scheduling.priority.threadId != GetCurrentThreadId());
        check(malformed ? "MMCSS failure path preserves process and caller priorities" : "MMCSS processing preserves process and caller priorities",
            scheduling.priorityUnchanged);
        check(malformed ? "worker timer wakes actual processing thread before malformed packet exit" : "worker timer wakes actual processing thread before PCM output",
            scheduling.stopped && scheduling.highResolutionIdleWaits > 0);
    }
    check("worker service blocks editor and state reentry until one completed save", WorkerShutdownTests::reentrantShutdown(session,
        directory.getChildFile("reentrant-shutdown.aura")));
    check("oversized plugin state publishes save failure instead of success", WorkerShutdownTests::failedSave(session,
        directory.getChildFile("failed-state.aura")));
    check("router finish confirms saved result from its actual isolated child without hardware", WorkerShutdownTests::routerFinish(executable, session, directory));
    check("audio-fault finish preserves acknowledged MASTER from real worker without replacing original session", WorkerShutdownTests::routerFinish(executable, session, directory, true));
    // Match production's one immutable prepared receipt per worker directory.
    // Earlier shutdown fixtures must not publish discovery for this live worker.
    const auto mixerDirectory = directory.getChildFile("live-mixer");
    mixerDirectory.createDirectory();
    const auto exported = mixerDirectory.getChildFile("saved-worker.aura");
    transport::WorkerProcess worker;
    const bool launched = worker.launch(std::wstring(executable.getFullPathName().toWideCharPointer()), std::wstring(session.getFullPathName().toWideCharPointer()),
        transport::WorkerProcess::Kind::graph, 10000, exported.getFullPathName().toWideCharPointer());
    check("launch actual owned DSP worker", launched);
    const auto readinessObservedAt = GetTickCount64();
    const bool ready = launched && await([&] { const auto s = worker.poll(); return s.phase == transport::WorkerProcess::Phase::ready || s.phase == transport::WorkerProcess::Phase::failed; });
    check("actual graph worker is ready before mixer attaches", ready && worker.snapshot().phase == transport::WorkerProcess::Phase::ready);
    const auto readinessSnapshot = worker.snapshot();
    auto* readiness = new juce::DynamicObject();
    readiness->setProperty("elapsedMs", juce::int64(GetTickCount64() - readinessObservedAt));
    readiness->setProperty("observationSatisfied", ready);
    readiness->setProperty("phase", int(readinessSnapshot.phase));
    readiness->setProperty("winError", juce::int64(readinessSnapshot.winError));
    readiness->setProperty("exitCodeValid", readinessSnapshot.exitCodeValid);
    readiness->setProperty("exitCode", juce::int64(readinessSnapshot.exitCode));
    readiness->setProperty("initializationError", juce::String::fromUTF8(readinessSnapshot.initializationError.c_str()));
    readiness->setProperty("readyPublication", worker.channel() ? int(transport::acquire(worker.channel()->ready)) : -1);
    HANDLE exact = launched ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, worker.snapshot().processId) : nullptr;
    const auto handleError = exact ? ERROR_SUCCESS : launched ? GetLastError() : ERROR_INVALID_HANDLE;
    const auto exactWait = exact ? WaitForSingleObject(exact, 0) : WAIT_FAILED;
    const auto exactWaitError = exact && exactWait == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    readiness->setProperty("processHandleError", juce::int64(handleError));
    readiness->setProperty("processWaitResult", juce::int64(exactWait));
    readiness->setProperty("processWaitError", juce::int64(exactWaitError));
    bool member = false; check("retain exact worker HANDLE with owned job membership", exact && !worker.queryJobMembership(exact, member) && member);
    auto controlView = std::make_unique<SystemControlView>(false); controlView->stopTimer();
    auto& client = controlView->controls;
    const bool attached = exact && client.attachVerified(worker.mappingName() + L"-Control", GetCurrentProcessId(), worker.snapshot().processId, exact);
    check("desktop attaches independent control mapping to exact worker", attached);
    check("worker publishes actual two-lane graph snapshot", attached && await([&] { client.poll(); return client.current(); })
        && client.snapshot().laneCount == 2 && client.snapshot().lanes[0].slotCount == 1
        && juce::String::fromUTF8(client.snapshot().lanes[0].slots[0].name) == "Trim");
    bool audioGood = ready && worker.snapshot().phase == transport::WorkerProcess::Phase::ready;
    uint64_t sequence = 0, late = 0; double maximumError = 0;
    auto sample = [&](float left, float right, float inputLevel = .2f, bool oppositePolarity = false)
    {
        if (!audioGood || !worker.channel()) return false;
        transport::Packet input{}, output{}; bool complete = true;
        // Advance all 20ms gain/bypass ramps with real synthetic samples.
        for (int block = 0; block < 12; ++block)
        {
            input = {}; input.sequence = ++sequence; input.count = transport::frames;
            for (auto& channel : input.audio) channel.fill(inputLevel);
            if (oppositePolarity) input.audio[1].fill(-inputLevel);
            complete &= transport::push(worker.channel()->input, input)
                && await([&] { return transport::renderAt(worker.channel()->output, sequence, output, late); });
            if (!complete) { audioGood = false; return false; }
        }
        double localError = 0;
        for (int ch = 0; ch < 2; ++ch) for (uint32_t i = 0; i < output.count; ++i)
            localError = std::max(localError, std::abs(double(output.audio[ch][i]) - (ch ? right : left)));
        maximumError = std::max(maximumError, localError); return localError <= 2e-6;
    };
    struct CommandObservation
    {
        bool sent = false, acknowledged = false;
        size_t pending = 0;
        uint64_t elapsed = 0, revisionBefore = 0, revisionAfter = 0;
        uint32_t flags = 0;
        control::RmsMatchView rms{};
        juce::String error;
    };
    auto command = [&](control::Op op, uint32_t lane, double value, uint32_t slot = 0, CommandObservation* observation = nullptr)
    {
        const auto began = observation ? GetTickCount64() : 0;
        const auto revision = observation ? client.snapshot().revision : 0;
        const bool sent = client.send({0, op, lane, slot, value});
        const bool acknowledged = sent && await([&] { client.poll(); return client.pendingCount() == 0; });
        if (observation)
        {
            observation->sent = sent; observation->acknowledged = acknowledged; observation->pending = client.pendingCount();
            observation->elapsed = GetTickCount64() - began; observation->revisionBefore = revision;
            observation->revisionAfter = client.snapshot().revision; observation->flags = client.snapshot().flags;
            observation->rms = client.snapshot().rms; observation->error = client.lastError();
        }
        return acknowledged && client.lastError().isEmpty();
    };
    if (attached && client.current())
    {
        check("initial saved Trim state processes real cross-process audio", sample(wetLevel, wetLevel));
        const float halfMix = .5f * .2f + .5f * wetLevel;
        check("HOST MIX ACK controls real worker dry wet samples", command(control::Op::hostMix, 0, .5)
            && client.snapshot().lanes[0].slots[0].hostMix == .5f && sample(halfMix, halfMix));
        check("HOST MIX bypass keeps stored ratio and aligns the dry output", command(control::Op::bypass, 0, 1)
            && client.snapshot().lanes[0].slots[0].hostMix == .5f && sample(.2f, .2f));
        check("HOST MIX unbypass restores stored ratio before subsequent worker checks", command(control::Op::bypass, 0, 0)
            && sample(halfMix, halfMix) && command(control::Op::hostMix, 0, 1) && sample(wetLevel, wetLevel));
        check("acknowledged lane gain changes actual samples", command(control::Op::gainDb, 0, -6.020599913) && sample(wetLevel * .5f, wetLevel * .5f));
        check("acknowledged pan changes only expected channel", command(control::Op::gainDb, 0, 0) && command(control::Op::pan, 0, .5) && sample(wetLevel * .5f, wetLevel));
        check("acknowledged mute smooths actual audio to silence", command(control::Op::mute, 0, 1) && sample(0, 0));
        check("parallel solo actually selects other bus", command(control::Op::mute, 0, 0) && command(control::Op::pan, 0, 0)
            && command(control::Op::mute, 1, 0) && command(control::Op::solo, 1, 1) && sample(.2f, .2f));
        check("slot bypass changes actual output after transition", command(control::Op::solo, 1, 0) && command(control::Op::mute, 1, 1)
            && command(control::Op::bypass, 0, 1, 0) && sample(.2f, .2f));
        check("reactivated slot returns saved processing", command(control::Op::bypass, 0, 0, 0) && sample(wetLevel, wetLevel));
        check("master gain changes actual mixed output", command(control::Op::gainDb, control::masterLane, -6.020599913) && sample(wetLevel * .5f, wetLevel * .5f));
        check("whole-chain reference changes actual worker audio after transition", command(control::Op::referenceInput, control::masterLane, 1)
            && (client.snapshot().flags & 4) && sample(.1f, .1f));
        check("reference still respects master mute", command(control::Op::mute, control::masterLane, 1) && sample(0, 0)
            && command(control::Op::mute, control::masterLane, 0) && sample(.1f, .1f));
        check("return from reference restores processed worker audio", command(control::Op::referenceInput, control::masterLane, 0)
            && !(client.snapshot().flags & 4) && sample(wetLevel * .5f, wetLevel * .5f));
        const auto delta = (wetLevel - .2f) * .25f;
        check("worker audition delivers signed stereo difference after master gain",
            command(control::Op::differenceAudition, control::masterLane, 1)
            && (client.snapshot().flags & control::comparisonAuditionFlags) == control::differenceAuditionFlag
            && sample(delta, -delta, .2f, true));
        check("master mute and return to processed both work from delta audition",
            command(control::Op::mute, control::masterLane, 1) && sample(0, 0)
            && command(control::Op::mute, control::masterLane, 0) && sample(delta, -delta, .2f, true)
            && command(control::Op::referenceInput, control::masterLane, 0)
            && !(client.snapshot().flags & control::comparisonAuditionFlags) && sample(wetLevel * .5f, wetLevel * .5f));
        bool measured = command(control::Op::rmsMeasure, control::masterLane, 0);
        for (int window = 0; window < 30 && measured; ++window) measured &= sample(wetLevel * .5f, wetLevel * .5f);
        measured &= await([&] { client.poll(); return client.snapshot().rms.phase == 4; });
        check("whole-chain RMS command measures actual worker samples without automatic gain", measured
            && client.snapshot().rms.issue == 0 && client.snapshot().rms.measuredFrames == 48000
            && std::abs(client.snapshot().rms.differenceDb - trimDb) < .001
            && client.snapshot().rms.referenceTrimDb == 0 && client.snapshot().rms.wetTrimDb == 0);
        check("explicit RMS apply attenuates louder reference in actual worker", measured
            && command(control::Op::rmsApply, control::masterLane, 0)
            && command(control::Op::referenceInput, control::masterLane, 1) && sample(wetLevel * .5f, wetLevel * .5f)
            && std::abs(client.snapshot().rms.referenceTrimDb - trimDb) < .001);
        check("RMS reset restores actual reference amplitude", command(control::Op::rmsReset, control::masterLane, 0) && sample(.1f, .1f)
            && client.snapshot().rms.referenceTrimDb == 0);
        check("processed path remains original after temporary RMS comparison", command(control::Op::referenceInput, control::masterLane, 0)
            && sample(wetLevel * .5f, wetLevel * .5f));
        // Real IPC sine frames rather than DC: K weighting rejects DC. The
        // graph has a constant Trim, so the independent expected LU difference
        // equals that saved gain and measurement itself must not change PCM.
        const auto loudnessBegan = GetTickCount64();
        CommandObservation loudnessCommand;
        bool loudness = command(control::Op::loudnessMeasure, control::masterLane, 0, 0, &loudnessCommand);
        const bool loudnessCommandSucceeded = loudness;
        struct Mismatch { uint64_t sequence; int channel; uint32_t frame; double expected, actual; };
        std::optional<Mismatch> firstMismatch;
        uint64_t toneFrame = 0, renderedFrames = 0, sentBlocks = 0, renderedBlocks = 0, attemptedBlocks = 0;
        uint64_t sendFailureSequence = 0, renderFailureSequence = 0;
        const auto lateBeforeLoudness = late;
        for (int block = 0; block < 800 && loudness; ++block)
        {
            ++attemptedBlocks;
            transport::Packet input{}, output{}; input.sequence = ++sequence; input.count = transport::frames;
            for (uint32_t i = 0; i < input.count; ++i, ++toneFrame)
                input.audio[0][i] = input.audio[1][i] = .2f * float(std::sin(juce::MathConstants<double>::twoPi * 1000.0 * double(toneFrame) / 48000.0));
            const bool sent = transport::push(worker.channel()->input, input);
            if (sent) ++sentBlocks; else sendFailureSequence = sequence;
            loudness = sent && await([&] { return transport::renderAt(worker.channel()->output, sequence, output, late); });
            if (loudness) { ++renderedBlocks; renderedFrames += output.count; }
            else if (sent) renderFailureSequence = sequence;
            if (loudness) for (int ch = 0; ch < 2; ++ch) for (uint32_t i = 0; i < output.count; ++i)
            {
                const double actual = output.audio[ch][i], expected = double(input.audio[ch][i]) * double(wetLevel) / .4;
                const bool matches = std::abs(actual - expected) < 2e-6;
                if (!matches && !firstMismatch) firstMismatch = Mismatch{output.sequence, ch, i, expected, actual};
                loudness &= matches;
            }
            // Observe the finished acquisition while feeding. Continuing to
            // the 800-packet safety ceiling can let a valid result expire on
            // a slow synthetic IPC scheduler before its first observation.
            client.poll();
            if (client.current() && client.snapshot().rms.phase == 4) break;
        }
        const bool acquisitionPcm = loudness;
        const bool loudnessPhaseReached = await([&] { client.poll(); return client.snapshot().rms.phase == 4; });
        loudness &= loudnessPhaseReached;
        const auto loudnessState = [&](const control::RmsMatchView& rms, uint32_t flags)
        {
            auto* data = new juce::DynamicObject; data->setProperty("phase", int(rms.phase)); data->setProperty("issue", int(rms.issue));
            data->setProperty("measuredFrames", juce::int64(rms.measuredFrames)); data->setProperty("differenceDb", rms.differenceDb);
            data->setProperty("wetTrimDb", rms.wetTrimDb); data->setProperty("referenceTrimDb", rms.referenceTrimDb);
            data->setProperty("flags", int(flags)); data->setProperty("referenceInput", bool(flags & 4u));
            return juce::var(data);
        };
        auto* details = new juce::DynamicObject; loudnessDiagnostics = juce::var(details);
        auto* initial = new juce::DynamicObject; initial->setProperty("sent", loudnessCommand.sent);
        initial->setProperty("ackDrained", loudnessCommand.acknowledged); initial->setProperty("succeeded", loudnessCommandSucceeded);
        initial->setProperty("error", loudnessCommand.error); initial->setProperty("pending", int(loudnessCommand.pending));
        initial->setProperty("elapsedMs", juce::int64(loudnessCommand.elapsed));
        initial->setProperty("revisionBefore", juce::String(loudnessCommand.revisionBefore)); initial->setProperty("revisionAfter", juce::String(loudnessCommand.revisionAfter));
        initial->setProperty("state", loudnessState(loudnessCommand.rms, loudnessCommand.flags)); details->setProperty("initialCommand", juce::var(initial));
        details->setProperty("attemptedBlocks", juce::int64(attemptedBlocks)); details->setProperty("sentBlocks", juce::int64(sentBlocks));
        details->setProperty("renderedBlocks", juce::int64(renderedBlocks)); details->setProperty("generatedFrames", juce::int64(toneFrame));
        details->setProperty("renderedFrames", juce::int64(renderedFrames)); details->setProperty("lateOutputs", juce::int64(late - lateBeforeLoudness));
        details->setProperty("sendFailureSequence", juce::String(sendFailureSequence)); details->setProperty("renderFailureSequence", juce::String(renderFailureSequence));
        details->setProperty("acquisitionPcm", acquisitionPcm); details->setProperty("phaseReached", loudnessPhaseReached);
        details->setProperty("acquisitionElapsedMs", juce::int64(GetTickCount64() - loudnessBegan));
        if (firstMismatch)
        {
            auto* mismatch = new juce::DynamicObject; mismatch->setProperty("sequence", juce::String(firstMismatch->sequence));
            mismatch->setProperty("channel", firstMismatch->channel); mismatch->setProperty("frame", int(firstMismatch->frame));
            mismatch->setProperty("expected", firstMismatch->expected);
            mismatch->setProperty("actual", std::isfinite(firstMismatch->actual) ? juce::var(firstMismatch->actual)
                : juce::var(std::isnan(firstMismatch->actual) ? "NaN" : firstMismatch->actual < 0 ? "-Infinity" : "Infinity"));
            details->setProperty("firstMismatch", juce::var(mismatch));
        }
        else details->setProperty("firstMismatch", juce::var());
        const auto observeLoudness = [&](const char* stage)
        {
            auto state = loudnessState(client.snapshot().rms, client.snapshot().flags);
            state.getDynamicObject()->setProperty("elapsedMs", juce::int64(GetTickCount64() - loudnessBegan));
            state.getDynamicObject()->setProperty("controlError", client.lastError());
            state.getDynamicObject()->setProperty("maximumSampleErrorSoFar", maximumError); details->setProperty(stage, state);
        };
        observeLoudness("acquisition");
        check("short-term loudness measures real worker sine without changing output", loudness
            && (client.snapshot().flags & control::shortTermMatchFlag) && client.snapshot().rms.issue == 0
            && client.snapshot().rms.measuredFrames == 144000 && std::abs(client.snapshot().rms.differenceDb - trimDb) < .001
            && client.snapshot().rms.wetTrimDb == 0 && client.snapshot().rms.referenceTrimDb == 0);
        check("short-term apply uses same attenuation-only reference audition", loudness
            && command(control::Op::rmsApply, control::masterLane, 0)
            && command(control::Op::referenceInput, control::masterLane, 1) && sample(wetLevel * .5f, wetLevel * .5f)
            && std::abs(client.snapshot().rms.referenceTrimDb - trimDb) < .001);
        details->setProperty("applySkippedByAcquisition", !loudness); observeLoudness("afterApply");
        check("short-term reset restores actual PCM without changing session gain", command(control::Op::rmsReset, control::masterLane, 0)
            && sample(.1f, .1f) && command(control::Op::referenceInput, control::masterLane, 0) && sample(wetLevel * .5f, wetLevel * .5f));
        observeLoudness("afterReset");
        const auto badBefore = client.snapshot().lanes[0].gainDb;
        check("invalid NaN gain never enters command queue", !client.send({0, control::Op::gainDb, 0, 0, std::numeric_limits<double>::quiet_NaN()})
            && client.pendingCount() == 0 && client.snapshot().lanes[0].gainDb == badBefore);
        check("master pan is rejected rather than pretending to affect DSP", !client.send({0, control::Op::pan, control::masterLane, 0, .5}));
        bool queued = true;
        for (uint32_t i = 0; i < control::capacity; ++i) queued &= client.send({0, control::Op::pan, 0, 0, double(i) / 20});
        const bool fullRejected = !client.send({0, control::Op::pan, 0, 0, .9});
        check("finite outstanding command budget explicitly rejects ninth request", queued && fullRejected && client.pendingCount() == control::capacity);
        check("ordered acknowledgements drain without losing queued controls", await([&] { client.poll(); return client.pendingCount() == 0; })
            && client.lastError().isEmpty() && std::abs(client.snapshot().lanes[0].pan - .35f) < 1e-6);
        // Model a desktop paint/dialog pause, not a worker failure. The actual
        // child continues publishing telemetry into its independent ring.
        const auto beforeDesktopPause = client.snapshot().revision;
        Sleep(1600);
        check("queued real worker telemetry restores controls after desktop pause", !client.current()
            && command(control::Op::pan, 0, 0) && client.snapshot().revision > beforeDesktopPause
            && sample(wetLevel * .5f, wetLevel * .5f));
        check("worker-native editor really opens", command(control::Op::editor, 0, 1, 0) && (client.snapshot().lanes[0].slots[0].flags & 4));
        check("DSP keeps processing while actual editor exists", command(control::Op::pan, 0, 0) && command(control::Op::gainDb, control::masterLane, 0) && sample(wetLevel, wetLevel));
        check("editor close is acknowledged and destroys owned editor", command(control::Op::editor, 0, 0, 0) && !(client.snapshot().lanes[0].slots[0].flags & 4));
        check("protection choice is explicit in acknowledged snapshot", command(control::Op::protection, control::masterLane, 1) && (client.snapshot().flags & 1));
        check("restore transparent protection choice", command(control::Op::protection, control::masterLane, 0) && !(client.snapshot().flags & 1));
        check("recent actual DSP peak reaches control snapshot", await([&] { client.poll(); return client.snapshot().outputPeak > .099f; }) && client.snapshot().inputPeak > .199f);
        int mixerCommands = 0;
        controlView->routeDirectory = mixerDirectory; controlView->observed.phase = RouteProcess::Phase::active;
        controlView->observed.processId = GetCurrentProcessId(); controlView->observed.cleanupComplete = false;
        FILETIME ownerCreated{}, ownerExited{}, ownerKernel{}, ownerUser{};
        if (GetProcessTimes(GetCurrentProcess(), &ownerCreated, &ownerExited, &ownerKernel, &ownerUser))
            controlView->observed.ownerCreated = (uint64_t(ownerCreated.dwHighDateTime) << 32) | ownerCreated.dwLowDateTime;
        auto* controlStatus = new juce::DynamicObject; controlStatus->setProperty("phase", "running");
        controlStatus->setProperty("workerPid", juce::int64(client.attachedPid())); controlStatus->setProperty("workerGeneration", "0");
        controlView->observed.routeStatus = juce::var(controlStatus);
        controlView->mixerOpen = true; controlView->mixerDirectory = mixerDirectory;
        controlView->mixerOwner = GetCurrentProcessId(); controlView->mixerOwnerCreated = controlView->observed.ownerCreated;
        controlView->mixerWorker = client.attachedPid(); controlView->mixerWorkerCreated = client.attachedCreated();
        WorkerMixer mixer([&](control::Command c) { ++mixerCommands; return controlView->sendLiveMixerCommand(c); });
        topology::Snapshot prepared;
        juce::String topologyError;
        const bool discovered = topology::readPreparedTopology(topology::preparedTopologyFile(mixerDirectory),
            client.attachedPid(), client.attachedCreated(), prepared, topologyError);
        check("mixer reads topology published by exact live worker", discovered);
        if (discovered)
        {
            mixer.setTopology(prepared); controlView->mixerTargetTopology = prepared; ++controlView->mixerTopologyEpoch;
            controlView->mixerTopologyOwner = SystemControlView::MixerTargetOwner{controlView->routeDirectory, controlView->observed.processId,
                client.attachedPid(), controlView->observed.ownerCreated, client.attachedCreated(), controlView->mixerTopologyEpoch, "0"};
        }
        mixer.update(client.snapshot(), client.current(), client.pendingCount(), client.lastError());
        std::function<juce::Component*(juce::Component&, const juce::String&)> findMixerControl;
        findMixerControl = [&](juce::Component& component, const juce::String& identity) -> juce::Component*
        {
            if (component.getComponentID() == identity) return &component;
            for (auto* child : component.getChildren())
                if (auto* found = findMixerControl(*child, identity)) return found;
            return nullptr;
        };
        auto mixerSlider = [&](const juce::String& identity)
        { return dynamic_cast<juce::Slider*>(findMixerControl(mixer, identity)); };
        auto beginMixerText = [&](juce::Slider* slider, const juce::String& text) -> juce::TextEditor*
        {
            if (!slider) return nullptr;
            slider->showTextBox();
            for (auto* child : slider->getChildren())
                if (auto* label = dynamic_cast<juce::Label*>(child))
                    if (auto* editor = label->getCurrentTextEditor())
                    { editor->setText(text, false); return editor; }
            return nullptr;
        };
        auto enterMixerText = [&](const juce::String& identity, const juce::String& text)
        {
            auto* slider = mixerSlider(identity);
            if (!beginMixerText(slider, text)) return false;
            slider->hideTextBox(false); return true;
        };
        auto turnMixerPan = [&](double value)
        {
            auto* slider = mixerSlider("lane-0-pan");
            if (!slider || !slider->isEnabled() || !slider->isVisible()) return false;
            slider->setValue(value, juce::sendNotificationSync); return true;
        };
        auto settleMixer = [&]
        {
            const bool settled = await([&] { client.poll(); controlView->flushMixerTargets(); return client.pendingCount() == 0 && !controlView->mixerTargetsBusy(); }) && client.lastError().isEmpty();
            mixer.update(client.snapshot(), client.current(), client.pendingCount(), client.lastError()); return settled;
        };
        auto* wetKnob = mixerSlider("lane-0-node-0-host-mix");
        const auto beforeMixTelemetry = mixerCommands;
        const bool mixObserved = command(control::Op::hostMix, 0, .375);
        mixer.update(client.snapshot(), client.current(), client.pendingCount(), client.lastError());
        check("real worker HOST MIX telemetry updates its knob without resending", mixObserved && wetKnob
            && wetKnob->getValue() == 37.5 && mixerCommands == beforeMixTelemetry && !client.pendingCount());
        check("real worker HOST MIX percent entry reaches acknowledged PCM", enterMixerText("lane-0-node-0-host-mix", "62.5%")
            && settleMixer() && client.snapshot().lanes[0].slots[0].hostMix == .625f
            && sample(.375f * .2f + .625f * wetLevel, .375f * .2f + .625f * wetLevel));
        const int beforeBadMix = mixerCommands;
        check("invalid HOST MIX percentage retains actual worker value", enterMixerText("lane-0-node-0-host-mix", "101%")
            && mixerCommands == beforeBadMix && client.snapshot().lanes[0].slots[0].hostMix == .625f);
        check("restore full wet HOST MIX before existing mixer checks", command(control::Op::hostMix, 0, 1) && settleMixer() && sample(wetLevel, wetLevel));
        juce::String initialBalanceText;
        if (auto* slider = mixerSlider("lane-0-pan")) for (auto* child : slider->getChildren())
            if (auto* label = dynamic_cast<juce::Label*>(child)) initialBalanceText = label->getText();
        check("balance starts with a compact C readout before the first gesture", initialBalanceText == "C");
        check("MASTER text commits acknowledged real worker attenuation", enterMixerText("lane-8-gain", "-12.5DB") && settleMixer()
            && std::abs(client.snapshot().lanes[control::masterLane].gainDb + 12.5f) < 1e-6);
        check("bus text gain and L25 balance entry commit acknowledged values", enterMixerText("lane-0-gain", "-3.2dB") && settleMixer()
            && enterMixerText("lane-0-pan", "L25") && settleMixer()
            && std::abs(client.snapshot().lanes[0].gainDb + 3.2f) < 1e-6 && client.snapshot().lanes[0].pan == -.25f);
        const float textLevel = wetLevel * float(std::pow(10.0, (-12.5 - 3.2) / 20));
        check("real worker PCM follows MASTER bus and native balance knob", sample(textLevel, textLevel * .75f));
        check("R25 text entry changes actual stereo PCM and formats the balance readout", enterMixerText("lane-0-pan", "R25") && settleMixer()
            && client.snapshot().lanes[0].pan == .25f && mixerSlider("lane-0-pan")->getTextFromValue(.25) == "R25"
            && sample(textLevel * .75f, textLevel));
        check("CENTER text entry restores actual centered PCM and compact C readout", enterMixerText("lane-0-pan", "CENTER") && settleMixer()
            && client.snapshot().lanes[0].pan == 0 && mixerSlider("lane-0-pan")->getTextFromValue(0) == "C"
            && sample(textLevel, textLevel));
        check("normalized balance text retains existing left balance arithmetic", enterMixerText("lane-0-pan", "-.25") && settleMixer()
            && client.snapshot().lanes[0].pan == -.25f && sample(textLevel, textLevel * .75f));
        for (const auto* invalid : {"L101", "R-25", "nan", "1.01", "oops"})
        {
            const int before = mixerCommands;
            check((juce::String("invalid balance entry sends no command: ") + invalid).toRawUTF8(),
                enterMixerText("lane-0-pan", invalid) && mixerCommands == before && client.pendingCount() == 0
                && client.snapshot().lanes[0].pan == -.25f);
        }
        auto* balance = mixerSlider("lane-0-pan");
        const int beforeBalanceTyping = mixerCommands;
        auto* balanceTyped = beginMixerText(balance, "R37");
        mixer.update(client.snapshot(), client.current(), client.pendingCount(), client.lastError());
        check("worker refresh preserves in-progress balance text", balanceTyped && balanceTyped->getText() == "R37"
            && mixerCommands == beforeBalanceTyping && balance->getValue() == -.25);
        if (balance) balance->hideTextBox(true);
        check("cancelled balance entry preserves actual samples", mixerCommands == beforeBalanceTyping && client.pendingCount() == 0
            && sample(textLevel, textLevel * .75f));
        for (const auto* invalid : {"", "oops", "19dB", "-61dB", "nan", "inf", "1e999", "-12oops", "+-1", "1ms"})
        {
            const int before = mixerCommands;
            check((juce::String("invalid MASTER text sends no worker command: ") + invalid).toRawUTF8(),
                enterMixerText("lane-8-gain", invalid) && mixerCommands == before && client.pendingCount() == 0
                && client.snapshot().lanes[control::masterLane].gainDb == -12.5f);
        }
        check("invalid text leaves actual worker PCM unchanged", sample(textLevel, textLevel * .75f));
        auto* masterGain = mixerSlider("lane-8-gain"); const int beforeTyping = mixerCommands;
        auto* typed = beginMixerText(masterGain, "-10.25dB");
        mixer.update(client.snapshot(), client.current(), client.pendingCount(), client.lastError());
        check("worker snapshot refresh preserves in-progress MASTER entry", typed && typed->getText() == "-10.25dB"
            && mixerCommands == beforeTyping && masterGain->getValue() == -12.5);
        if (masterGain) masterGain->hideTextBox(true);
        check("discarded MASTER entry sends no command", mixerCommands == beforeTyping && client.pendingCount() == 0);
        check("native balance knob commits real normalized balance", turnMixerPan(.4) && settleMixer()
            && sample(textLevel * .6f, textLevel));
        check("centering native balance knob restores actual centered samples", turnMixerPan(0) && settleMixer()
            && sample(textLevel, textLevel));
        auto* panReset = mixerSlider("lane-0-pan");
        const auto time = juce::Time::getCurrentTime();
        const auto down = panReset ? panReset->getLocalBounds().getCentre().toFloat() : juce::Point<float>{};
        const auto panEvent = [&](juce::Point<float> point, bool dragged, int clicks = 1)
        { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
            juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
            panReset, panReset, time, down, time, clicks, dragged); };
        if (panReset) { panReset->mouseDown(panEvent(down, false)); panReset->mouseDrag(panEvent(down.translated(0, -30), true)); }
        const bool sentBeforeUp = panReset && panReset->getValue() != 0 && client.pendingCount() == 1;
        bool burst = true;
        for (int i = 0; i < 32; ++i) burst &= turnMixerPan(double(i + 1) / 40);
        check("actual cabinet burst sends before release with one numeric command in flight", sentBeforeUp && burst && client.pendingCount() == 1
            && controlView->mixerTargetCount() == 1 && controlView->mixerTargetsBusy());
        if (panReset) panReset->mouseUp(panEvent(down.translated(0, -30), true));
        const bool muteDuringPan = controlView->monitorMuteReady() && !controlView->monitorCommandReady();
        controlView->requestMonitor(control::Op::mute);
        const auto muteQueueSize = client.pendingCount();
        controlView->requestMonitor(control::Op::mute); // Still awaiting the first mute ACK.
        check("MASTER mute accepts ordinary pan traffic but rejects a second pre-ACK toggle", muteDuringPan
            && muteQueueSize == 2 && client.pendingCount() == muteQueueSize && client.hasPending(control::Op::mute)
            && !controlView->monitorMuteReady() && !controlView->backgroundMuteAction().enabled);
        check("muting during a cabinet burst preserves final pan and settles to real silence", settleMixer()
            && std::abs(client.snapshot().lanes[0].pan - .8f) < 1e-6
            && (client.snapshot().lanes[control::masterLane].flags & 1) && sample(0, 0));
        controlView->requestMonitor(control::Op::mute);
        check("acknowledged unmute exposes the retained pan PCM", settleMixer()
            && !(client.snapshot().lanes[control::masterLane].flags & 1) && sample(textLevel * .2f, textLevel));
        auto clickOutputMute = [&](bool muted)
        {
            auto* button = dynamic_cast<juce::Button*>(findMixerControl(mixer, "lane-8-mute"));
            if (!button || !button->isEnabled() || !button->isVisible() || !button->onClick) return false;
            button->setToggleState(muted, juce::dontSendNotification); button->onClick(); return true;
        };
        const bool outputPanBurst = turnMixerPan(.7) && turnMixerPan(.8);
        const bool outputMuteClicked = clickOutputMute(true);
        check("actual OUTPUT mute callback accepts pan traffic and rejects duplicate pre-ACK mute", outputPanBurst && outputMuteClicked
            && client.pendingCount() == 2 && client.hasPending(control::Op::mute) && controlView->mixerTargetCount() == 1
            && !controlView->sendLiveMixerCommand({0, control::Op::mute, control::masterLane, 0, 0}) && client.pendingCount() == 2);
        check("actual OUTPUT mute preserves the final pan and produces real worker silence", settleMixer()
            && std::abs(client.snapshot().lanes[0].pan - .8f) < 1e-6
            && (client.snapshot().lanes[control::masterLane].flags & 1) && sample(0, 0));
        check("actual OUTPUT unmute callback restores retained stereo PCM", clickOutputMute(false) && settleMixer()
            && !(client.snapshot().lanes[control::masterLane].flags & 1) && sample(textLevel * .2f, textLevel));
        check("actual worker receives latest pan after a burst beyond eight and produces its stereo PCM", settleMixer()
            && std::abs(client.snapshot().lanes[0].pan - .8f) < 1e-6 && sample(textLevel * .2f, textLevel));
        for (int i = 0; i < 20; ++i) turnMixerPan(.79 - double(i) / 100);
        // Exercise the native double-click callback while its first command
        // is still awaiting a reply; no hardware or desktop peer.
        if (panReset) panReset->mouseDoubleClick(panEvent(down, false, 2));
        check("double-click default remains the final real worker target behind acknowledgements", panReset && settleMixer()
            && client.snapshot().lanes[0].pan == 0 && sample(textLevel, textLevel));
        bool saveBurst = true;
        for (int i = 0; i < 20; ++i) saveBurst &= turnMixerPan(double(i + 1) / 40);
        controlView->requestLiveSave();
        const bool saveWaited = saveBurst && controlView->mixerSaveRequest.has_value() && !client.savePending()
            && !controlView->sendLiveMixerCommand({0, control::Op::mute, 0, 0, 1});
        bool savePcm = true, savePumped = false;
        const bool savedLatest = await([&]
        {
            client.poll(); controlView->flushMixerTargets(); controlView->pollMixerSave();
            // The worker's unchanged save fence requires a completed block
            // after its ticket. Keep this synthetic source running while saving.
            if (client.savePending()) { savePumped = true; savePcm &= sample(textLevel * .5f, textLevel); }
            return !controlView->mixerSaveRequest && !controlView->mixerTargetsBusy() && !client.pendingCount();
        });
        const auto latestSave = client.saveResult();
        const auto latestFile = liveSessionFile(mixerDirectory, latestSave.sequence);
        const auto latestDocument = juce::JSON::parse(latestFile);
        check("production Save waits for the latest numeric tail and real worker snapshot contains it", saveWaited && savedLatest && savePumped && savePcm
            && latestSave.phase == WorkerControlClient::SavePhase::succeeded
            && hasSessionSlots(latestDocument) && double(latestDocument["lanes"][0]["pan"]) == .5);
        check("burst/save checks restore centered real PCM", turnMixerPan(0) && settleMixer() && sample(textLevel, textLevel));
        controlView->monitorGain.onDragStart();
        controlView->monitorGain.setValue(-1., juce::sendNotificationSync);
        controlView->monitorGain.setValue(-3., juce::sendNotificationSync);
        const bool volumeTail = controlView->monitorGainGesture && client.pendingCount() == 1;
        controlView->requestMonitor(control::Op::mute);
        controlView->flushMonitorGain();
        check("main-volume final target survives a concurrent mute before its gain ACK", volumeTail
            && client.pendingCount() == 2 && client.hasPending(control::Op::mute)
            && controlView->monitorGainGesture && controlView->monitorGainGesture->target == -3.f);
        controlView->monitorGain.onDragEnd();
        const bool volumeSettled = await([&]
        {
            client.poll(); controlView->flushMonitorGain();
            return !client.pendingCount() && !controlView->monitorGainGesture;
        });
        check("real worker retains final volume while the output is muted", volumeSettled
            && std::abs(client.snapshot().lanes[control::masterLane].gainDb + 3.f) < 1e-6
            && (client.snapshot().lanes[control::masterLane].flags & 1) && sample(0, 0));
        controlView->requestMonitor(control::Op::mute);
        check("unmute returns at the final dragged volume without a stale volume jump", settleMixer()
            && !(client.snapshot().lanes[control::masterLane].flags & 1)
            && sample(wetLevel * float(std::pow(10., (-3.2 - 3.) / 20.)), wetLevel * float(std::pow(10., (-3.2 - 3.) / 20.))));
        check("mute interaction checks restore original MASTER volume", command(control::Op::gainDb, control::masterLane, -12.5)
            && sample(textLevel, textLevel));
        check("text mixer test restores original graph before persistence checks", command(control::Op::gainDb, 0, 0)
            && command(control::Op::gainDb, control::masterLane, 0) && sample(wetLevel, wetLevel) && settleMixer());
        check("actual worker mixer renders without local processor copy", mixer.screenshot(directory.getChildFile("mixer-connected.png")).isEmpty());
        mixer.setSize(1040, 720); check("minimum mixer view renders", mixer.screenshot(directory.getChildFile("mixer-small.png")).isEmpty());
        mixer.update({}, false, 0, {}); check("disconnected mixer view renders without invented meters", mixer.screenshot(directory.getChildFile("mixer-disconnected.png")).isEmpty());
        check("open editor before worker shutdown exercises teardown", command(control::Op::editor, 0, 1, 0));
        check("modify actual worker mix before persistent shutdown", command(control::Op::gainDb, 0, -6.020599913)
            && command(control::Op::pan, 0, .25) && command(control::Op::hostMix, 0, .5)
            && sample(halfMix * .5f * .75f, halfMix * .5f));
    }
    else check("control handshake required for all actual action checks", false);
    const bool stopped = worker.stop();
    bool allRecovered = worker.snapshot().cleanupComplete;
    {
        std::array<double, 2> energies{};
        for (size_t mode = 0; mode < energies.size(); ++mode)
        {
            PluginLibrary library; ProcessGraph graph; graph.protection = false;
            auto slot = library.builtin("stereo-compressor");
            auto* compressor = slot ? dynamic_cast<CompressorProcessor*>(slot->processor.get()) : nullptr;
            bool configured = compressor && compressor->setParameterPlain("ratio", 4)
                && compressor->setParameterPlain("detectorHighpassHz", mode ? 120.f : 0.f);
            juce::MemoryBlock targets;
            if (configured) compressor->getStateInformation(targets);
            CompressorProcessor reference;
            reference.setStateInformation(targets.getData(), int(targets.getSize()));
            reference.prepareToPlay(48000, 256);
            if (slot) graph.lanes[0]->slots.push_back(std::move(slot));
            juce::String detail; const auto state = graph.session(&detail);
            const auto source = directory.getChildFile(mode ? "detector-hpf-on.aura" : "detector-hpf-off.aura");
            const auto saved = directory.getChildFile(mode ? "detector-hpf-on-saved.aura" : "detector-hpf-off-saved.aura");
            configured &= detail.isEmpty() && source.replaceWithText(juce::JSON::toString(state))
                && reference.stateWasAccepted() && targets.getSize() == (mode ? 36u : 32u);
            transport::WorkerProcess child;
            bool up = configured && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
                transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000)
                && await([&] { return child.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
            HANDLE process = up ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
            bool member = false;
            up &= process && !child.queryJobMembership(process, member) && member;
            double difference = 0; uint64_t localSequence = 0;
            for (int block = 0; up && block < 128; ++block)
            {
                transport::Packet input{}, output{}; input.sequence = ++localSequence; input.count = transport::frames;
                juce::AudioBuffer<float> expected(2, int(transport::frames)); juce::MidiBuffer midi;
                for (uint32_t n = 0; n < transport::frames; ++n)
                {
                    const double phase = 2 * juce::MathConstants<double>::pi * double(block * transport::frames + n) / 48000;
                    input.audio[0][n] = float(.5 * std::sin(40 * phase) + .025 * std::sin(1600 * phase));
                    input.audio[1][n] = -.7f * input.audio[0][n];
                    for (int ch = 0; ch < 2; ++ch) expected.setSample(ch, int(n), input.audio[size_t(ch)][n]);
                }
                reference.processBlock(expected, midi);
                up = transport::push(child.channel()->input, input) && SetEvent(child.inputReadyEvent())
                    && await([&] { return transport::pop(child.channel()->output, output); });
                up &= output.sequence == input.sequence && output.count == input.count;
                if (up) for (int ch = 0; ch < 2; ++ch) for (uint32_t n = 0; n < transport::frames; ++n)
                {
                    const double value = output.audio[size_t(ch)][n];
                    difference = std::max(difference, std::abs(value - expected.getSample(ch, int(n))));
                    if (block >= 64) energies[mode] += value * value;
                }
            }
            check(mode ? "actual HPF-on worker produces full programme matching processor PCM" : "actual legacy OFF worker retains full-band compressor PCM",
                up && difference <= 2e-7 && !reference.processingFailed());
            const bool detectorStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
            const auto restored = juce::JSON::parse(saved);
            check(mode ? "actual worker stop saves CMP2 detector target and releases original child" : "actual worker stop retains exact legacy CMP1 state",
                detectorStopped && child.snapshot().cleanupComplete && !child.snapshot().forced && child.snapshot().exitCodeValid
                && child.snapshot().exitCode == 0 && process && WaitForSingleObject(process, 0) == WAIT_OBJECT_0
                && hasSessionSlots(restored) && restored["lanes"][0]["slots"][0]["state"].toString() == state["lanes"][0]["slots"][0]["state"].toString());
            if (process) CloseHandle(process);
        }
        check("actual detector HPF reduces bass-driven broadband attenuation without cutting programme bass",
            energies[0] > 0 && energies[1] > energies[0] * 1.5);
    }
    check("cooperative owned worker stop succeeds with live editor", stopped && worker.snapshot().cleanupComplete && !worker.snapshot().forced
        && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 0 && exact && WaitForSingleObject(exact, 0) == WAIT_OBJECT_0);
    client.poll(); check("closed exact worker cannot retain live mixer controls", !client.current());
    check("closed exact worker rejects actions despite its cached snapshot", !client.send({0, control::Op::gainDb, 0, 0, 0}));
    client.close(); if (exact) CloseHandle(exact);
    const auto savedState = juce::JSON::parse(exported);
    const auto* savedLanes = savedState["lanes"].getArray();
    check("normal worker exit publishes actual modified mixer and plugin state", hasSessionSlots(savedState) && savedLanes && savedLanes->size() == 2
        && std::abs(double((*savedLanes)[0]["gainDb"]) + 6.020599913) < 1e-5 && double((*savedLanes)[0]["pan"]) == .25
        && (*savedLanes)[0]["slots"].isArray() && (*savedLanes)[0]["slots"][0]["state"].toString().isNotEmpty());
    check("normal worker exit persists nondefault HOST MIX with old-reader protection", double(savedState["lanes"][0]["slots"][0]["hostMix"]) == .5
        && savedState["requiredFeatures"].isArray() && savedState["requiredFeatures"].getArray()->contains(juce::var("host-mix-v1")));
    check("persistent shutdown leaves original session byte content unchanged", session.loadFileAsString() == originalContent);
    auto reloadAudio = [&](const juce::File& saved, float expectedLeft, float expectedRight)
    {
        transport::WorkerProcess restored;
        const bool up = restored.launch(executable.getFullPathName().toWideCharPointer(), saved.getFullPathName().toWideCharPointer())
            && await([&] { return restored.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        bool samples = up; transport::Packet input{}, output{}; uint64_t dropped = 0;
        for (uint64_t block = 1; samples && block <= 12; ++block)
        {
            input = {}; input.sequence = block; input.count = transport::frames;
            for (auto& channel : input.audio) channel.fill(.2f);
            samples &= transport::push(restored.channel()->input, input)
                && await([&] { return transport::renderAt(restored.channel()->output, block, output, dropped); });
        }
        samples &= std::abs(output.audio[0][255] - expectedLeft) < 2e-6 && std::abs(output.audio[1][255] - expectedRight) < 2e-6;
        const bool down = restored.stop(); allRecovered &= restored.snapshot().cleanupComplete;
        return samples && down && !restored.snapshot().forced && restored.snapshot().exitCodeValid && restored.snapshot().exitCode == 0;
    };
    const float savedMixLevel = .5f * .2f + .5f * wetLevel;
    check("new isolated worker restores saved mixer HOST MIX and real plugin processing", reloadAudio(exported, savedMixLevel * .5f * .75f, savedMixLevel * .5f));
    {
        transport::WorkerProcess collisionWorker;
        const bool started = collisionWorker.launch(executable.getFullPathName().toWideCharPointer(), session.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, exported.getFullPathName().toWideCharPointer());
        const bool refused = started && await([&] { return collisionWorker.poll().phase == transport::WorkerProcess::Phase::failed; });
        collisionWorker.stop(); allRecovered &= collisionWorker.snapshot().cleanupComplete;
        check("actual worker refuses foreign existing snapshot before ready", refused && savedState == juce::JSON::parse(exported)
            && collisionWorker.snapshot().initializationError.find("snapshot") != std::string::npos && !collisionWorker.snapshot().forced);
    }
    {
        const auto partial = directory.getChildFile("faulted-worker.aura"); transport::WorkerProcess faulted;
        const bool up = faulted.launch(executable.getFullPathName().toWideCharPointer(), session.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, partial.getFullPathName().toWideCharPointer())
            && await([&] { return faulted.poll().phase == transport::WorkerProcess::Phase::ready; });
        // The producer rejects count0 before publication. A valid-size packet
        // with unsupported flags actually reaches the worker's fault branch.
        transport::Packet bad{}; bad.sequence = 1; bad.count = transport::frames; bad.flags = 1;
        const bool failed = up && transport::push(faulted.channel()->input, bad)
            && await([&] { return faulted.poll().phase == transport::WorkerProcess::Phase::failed; });
        faulted.stop(); allRecovered &= faulted.snapshot().cleanupComplete;
        auto* diagnostic = new juce::DynamicObject(); diagnostic->setProperty("ready", up); diagnostic->setProperty("failureObserved", failed);
        diagnostic->setProperty("exitValid", faulted.snapshot().exitCodeValid); diagnostic->setProperty("exit", int(faulted.snapshot().exitCode));
        diagnostic->setProperty("forced", faulted.snapshot().forced); diagnostic->setProperty("error", int(faulted.snapshot().winError));
        diagnostic->setProperty("bytes", partial.getSize()); diagnostic->setProperty("exists", partial.existsAsFile());
        directory.getChildFile("faulted-owner.json").replaceWithText(juce::JSON::toString(juce::var(diagnostic)));
        check("DSP protocol fault cannot export a successful session", failed && faulted.snapshot().exitCodeValid
            && faulted.snapshot().exitCode != 0 && partial.existsAsFile() && partial.getSize() == 0 && !juce::JSON::parse(partial).isObject());
    }
    {
        const auto partial = directory.getChildFile("crashed-worker.aura"); transport::WorkerProcess crashed;
        const bool up = crashed.launch(executable.getFullPathName().toWideCharPointer(), session.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, partial.getFullPathName().toWideCharPointer())
            && await([&] { return crashed.poll().phase == transport::WorkerProcess::Phase::ready; });
        HANDLE child = up ? OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, crashed.snapshot().processId) : nullptr;
        bool owned = false;
        const bool killed = child && !crashed.queryJobMembership(child, owned) && owned && TerminateProcess(child, 23)
            && await([&] { return WaitForSingleObject(child, 0) == WAIT_OBJECT_0; });
        crashed.stop(); allRecovered &= crashed.snapshot().cleanupComplete;
        check("exact owned crashed worker cannot publish a saved session", killed && crashed.snapshot().exitCodeValid
            && crashed.snapshot().exitCode == 23 && crashed.snapshot().winError != 0 && partial.getSize() == 0 && !juce::JSON::parse(partial).isObject());
        if (child) CloseHandle(child);
    }
    {
        PluginLibrary calibrationLibrary; ProcessGraph graph; graph.protection = false;
        auto slot = calibrationLibrary.builtin("channel-alignment");
        auto* alignment = dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get());
        const bool configured = alignment && alignment->setParameterPlain("leftGainDb", -6)
            && alignment->setParameterPlain("leftDelayMs", 1) && alignment->setParameterPlain("rightInvert", 1);
        graph.master.slots.push_back(std::move(slot));
        juce::String captureError; const auto state = graph.session(&captureError);
        const auto source = directory.getChildFile("channel-alignment.aura");
        const auto saved = directory.getChildFile("channel-alignment-saved.aura");
        const bool written = configured && captureError.isEmpty() && source.replaceWithText(juce::JSON::toString(state));
        check("channel calibration serializes actual master state for worker", written);
        const auto calibrationBegan = GetTickCount64();
        transport::WorkerProcess child;
        const bool calibrationReady = written && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000)
            && await([&] { return child.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE process = calibrationReady ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
        bool calibrationMember = false; WorkerControlClient calibrationClient;
        const bool calibrationAttached = process && !child.queryJobMembership(process, calibrationMember) && calibrationMember
            && calibrationClient.attachVerified(child.mappingName() + L"-Control", GetCurrentProcessId(), child.snapshot().processId, process)
            && await([&] { calibrationClient.poll(); return calibrationClient.current(); });
        observeLifecycle("channel-alignment", "ready", child, calibrationClient, process, calibrationBegan, saved, control::masterLane)
            ->setProperty("operationSucceeded", calibrationAttached);
        check("channel calibration runs in verified owned worker with no compensating PDC", calibrationAttached
            && child.snapshot().latencyFrames == 0 && calibrationClient.snapshot().lanes[control::maxLanes].slotCount == 1);
        auto editor = [&](bool open)
        { return calibrationAttached && calibrationClient.send({0, control::Op::editor, control::masterLane, 0, open ? 1. : 0.})
            && await([&] { calibrationClient.poll(); return calibrationClient.pendingCount() == 0; }) && calibrationClient.lastError().isEmpty(); };
        check("channel calibration dedicated native editor opens inside DSP worker", editor(true));
        bool pcm = calibrationReady; uint64_t calibrationLate = 0; double difference = 0;
        for (uint64_t block = 1; pcm && block <= 32; ++block)
        {
            transport::Packet input{}, output{}; input.sequence = block; input.count = transport::frames;
            input.audio[0][0] = .4f; input.audio[1].fill(-.2f);
            pcm = transport::push(child.channel()->input, input)
                && await([&] { return transport::renderAt(child.channel()->output, block, output, calibrationLate); })
                && output.count == input.count && !output.flags && !calibrationLate;
            for (size_t n = 0; n < transport::frames && pcm; ++n)
            {
                const float expected = n == 48 ? .4f * float(std::pow(10., -6. / 20)) : 0.f;
                difference = std::max({difference, std::abs(double(output.audio[0][n]) - expected), std::abs(double(output.audio[1][n]) - .2f)});
            }
        }
        check("actual calibration worker PCM preserves independent delay gain and polarity", pcm && difference <= 2e-6);
        check("channel calibration editor closes without altering processing state", editor(false));
        const auto calibrationStopBegan = GetTickCount64();
        const bool calibrationStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
        observeLifecycle("channel-alignment", "stop", child, calibrationClient, process, calibrationStopBegan, saved, control::masterLane)
            ->setProperty("operationSucceeded", calibrationStopped);
        const auto savedDocument = juce::JSON::parse(saved);
        check("actual calibration worker saves exact state and releases owned child", calibrationStopped && child.snapshot().cleanupComplete
            && hasSessionSlots(savedDocument, control::masterLane) && hasSessionSlots(state, control::masterLane)
            && savedDocument["master"]["slots"][0]["state"].toString() == state["master"]["slots"][0]["state"].toString());
        calibrationClient.close(); if (process) CloseHandle(process);
    }
    {
        PluginLibrary fieldLibrary; ProcessGraph graph; graph.protection = false;
        auto slot = fieldLibrary.builtin("stereo-field");
        auto* fieldEffect = dynamic_cast<StereoFieldProcessor*>(slot->processor.get());
        const bool configured = fieldEffect && fieldEffect->setParameterPlain("widthPercent", 200) && fieldEffect->setParameterPlain("gainDb", -3);
        graph.master.slots.push_back(std::move(slot));
        juce::String captureError; const auto state = graph.session(&captureError);
        const auto source = directory.getChildFile("stereo-field.aura");
        const auto saved = directory.getChildFile("stereo-field-saved.aura");
        const bool written = configured && captureError.isEmpty() && source.replaceWithText(juce::JSON::toString(state));
        check("stereo field serializes actual master state for worker", written);
        transport::WorkerProcess child;
        const bool fieldReady = written && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000)
            && await([&] { return child.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE process = fieldReady ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
        bool fieldMember = false; WorkerControlClient fieldClient;
        const bool fieldAttached = process && !child.queryJobMembership(process, fieldMember) && fieldMember
            && fieldClient.attachVerified(child.mappingName() + L"-Control", GetCurrentProcessId(), child.snapshot().processId, process)
            && await([&] { fieldClient.poll(); return fieldClient.current(); });
        check("stereo field runs in verified owned worker with no compensating PDC", fieldAttached
            && child.snapshot().latencyFrames == 0 && fieldClient.snapshot().lanes[control::maxLanes].slotCount == 1);
        auto editor = [&](bool open)
        { return fieldAttached && fieldClient.send({0, control::Op::editor, control::masterLane, 0, open ? 1. : 0.})
            && await([&] { fieldClient.poll(); return fieldClient.pendingCount() == 0; }) && fieldClient.lastError().isEmpty(); };
        check("stereo field dedicated native editor opens inside DSP worker", editor(true));
        bool pcm = fieldReady; uint64_t fieldLate = 0; double difference = 0;
        for (uint64_t block = 1; pcm && block <= 32; ++block)
        {
            transport::Packet input{}, output{}; input.sequence = block; input.count = transport::frames;
            input.audio[0].fill(.4f); input.audio[1].fill(-.2f);
            pcm = transport::push(child.channel()->input, input)
                && await([&] { return transport::renderAt(child.channel()->output, block, output, fieldLate); })
                && output.count == input.count && !output.flags && !fieldLate;
            for (size_t n = 0; n < transport::frames && pcm; ++n)
            {
                const double fieldTrim=std::pow(10.,-3./20.); const double expected=.35*fieldTrim;
                difference = std::max({difference, std::abs(double(output.audio[0][n]) - expected), std::abs(double(output.audio[1][n]) + .25*fieldTrim)});
            }
        }
        check("actual field worker PCM matches normalized M/S width and output trim", pcm && difference <= 2e-6);
        check("stereo field editor closes without altering processing state", editor(false));
        const bool fieldStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
        const auto savedDocument = juce::JSON::parse(saved);
        check("actual field worker saves exact state and releases owned child", fieldStopped && child.snapshot().cleanupComplete
            && hasSessionSlots(savedDocument, control::masterLane) && hasSessionSlots(state, control::masterLane)
            && savedDocument["master"]["slots"][0]["state"].toString() == state["master"]["slots"][0]["state"].toString());
        fieldClient.close(); if (process) CloseHandle(process);
    }
    {
        PluginLibrary irLibrary; ProcessGraph graph; graph.protection = false;
        auto slot = irLibrary.builtin("matrix-ir");
        auto* ir = slot ? dynamic_cast<MatrixIrProcessor*>(slot->processor.get()) : nullptr;
        IrAsset asset; asset.sourceRate = 48000;
        asset.metadata = {"Mix worker fixture", "Owned synthetic diagonal response", "test data"};
        for (auto& path : asset.matrix) path.assign(1, 0);
        asset.matrix[0][0] = .5f; asset.matrix[3][0] = .25f;
        std::string detail;
        const bool configured = ir && ir->setOriginalAsset(asset, detail) && ir->setParameterPlain("mix", 50);
        graph.master.slots.push_back(std::move(slot));
        juce::String captureError; const auto state = graph.session(&captureError);
        const auto source = directory.getChildFile("ir-mix.aura"), saved = directory.getChildFile("ir-mix-saved.aura");
        const bool written = configured && captureError.isEmpty() && source.replaceWithText(juce::JSON::toString(state));
        check("IR mix serializes original asset and nondefault target for worker", written);
        transport::WorkerProcess child;
        const bool up = written && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000)
            && await([&] { return child.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE process = up ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
        bool irMixMember = false; WorkerControlClient irMixClient;
        const bool irMixAttached = process && !child.queryJobMembership(process, irMixMember) && irMixMember
            && irMixClient.attachVerified(child.mappingName() + L"-Control", GetCurrentProcessId(), child.snapshot().processId, process)
            && await([&] { irMixClient.poll(); return irMixClient.current(); });
        check("IR mix actual owned worker retains aligned convolution PDC", irMixAttached && child.snapshot().latencyFrames == 256);
        auto editorCommand = [&](bool open)
        { return irMixAttached && irMixClient.send({0, control::Op::editor, control::masterLane, 0, open ? 1. : 0.})
            && await([&] { irMixClient.poll(); return irMixClient.pendingCount() == 0; }) && irMixClient.lastError().isEmpty(); };
        check("IR mix dedicated native editor opens in actual worker", editorCommand(true)
            && (irMixClient.snapshot().lanes[control::masterLane].slots[0].flags & 4));
        bool pcm = up; uint64_t irMixLate = 0; double irMixError = 0;
        for (uint64_t block = 1; pcm && block <= 16; ++block)
        {
            transport::Packet input{}, output{}; input.sequence = block; input.count = transport::frames;
            input.audio[0].fill(.2f); input.audio[1].fill(-.4f);
            pcm = transport::push(child.channel()->input, input)
                && await([&] { return transport::renderAt(child.channel()->output, block, output, irMixLate); })
                && output.count == input.count && !output.flags && !irMixLate;
            for (size_t n = 0; n < transport::frames && pcm; ++n)
                irMixError = std::max({irMixError, std::abs(double(output.audio[0][n]) - (block == 1 ? 0 : .15)),
                    std::abs(double(output.audio[1][n]) - (block == 1 ? 0 : -.25))});
        }
        check("actual IR worker PCM mixes aligned dry and distinct stereo response", pcm && irMixError <= 2e-6);
        check("IR mix editor closes cleanly", editorCommand(false));
        const bool irMixStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
        const auto savedDocument = juce::JSON::parse(saved);
        check("actual IR mix worker saves exact combined state and releases child", irMixStopped && child.snapshot().cleanupComplete
            && hasSessionSlots(savedDocument, control::masterLane) && hasSessionSlots(state, control::masterLane)
            && savedDocument["master"]["slots"][0]["state"].toString() == state["master"]["slots"][0]["state"].toString());
        irMixClient.close(); if (process) CloseHandle(process);
    }
    {
        juce::String text("Preamp: -6 dB\n");
        for (int band = 1; band <= 10; ++band)
            text += "Filter " + juce::String(band) + ": ON PK Fc " + juce::String(100 * band) + " Hz Gain 0 dB Q 1\n";
        juce::String importError;
        const auto state = makeEqTextSession(text.toStdString(), "Ten filter worker fixture", importError);
        const auto source = directory.getChildFile("imported-eq.aura"), saved = directory.getChildFile("imported-eq-saved.aura");
        const bool written = state.isObject() && importError.isEmpty() && source.replaceWithText(juce::JSON::toString(state));
        check("imported ten-filter session serializes for actual worker", written);
        transport::WorkerProcess child;
        const bool up = written && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000)
            && await([&] { return child.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE process = up ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
        bool importMember = false; WorkerControlClient importClient;
        const bool eqImportAttached = process && !child.queryJobMembership(process, importMember) && importMember
            && importClient.attachVerified(child.mappingName() + L"-Control", GetCurrentProcessId(), child.snapshot().processId, process)
            && await([&] { importClient.poll(); return importClient.current(); });
        check("imported EQ worker exposes four serial slots and zero PDC", eqImportAttached && child.snapshot().latencyFrames == 0
            && importClient.snapshot().lanes[0].slotCount == 4);
        auto editorCommand = [&](bool open)
        { return eqImportAttached && importClient.send({0, control::Op::editor, 0, 0, open ? 1. : 0.})
            && await([&] { importClient.poll(); return importClient.pendingCount() == 0; }) && importClient.lastError().isEmpty(); };
        check("imported EQ native editor opens in owned worker", editorCommand(true));
        bool pcm = up; uint64_t importLate = 0; double importDifference = 0;
        const auto attenuation = std::pow(10., -6. / 20.);
        for (uint64_t block = 1; pcm && block <= 8; ++block)
        {
            transport::Packet input{}, output{}; input.sequence = block; input.count = transport::frames;
            input.audio[0].fill(.2f); input.audio[1].fill(-.4f);
            pcm = transport::push(child.channel()->input, input)
                && await([&] { return transport::renderAt(child.channel()->output, block, output, importLate); })
                && output.count == input.count && !output.flags && !importLate;
            for (size_t n = 0; n < transport::frames && pcm; ++n)
                importDifference = std::max({importDifference, std::abs(double(output.audio[0][n]) - .2 * attenuation),
                    std::abs(double(output.audio[1][n]) + .4 * attenuation)});
        }
        check("imported EQ actual stereo PCM applies preamp once across four processors", pcm && importDifference <= 2e-6);
        check("imported EQ native editor closes cleanly", editorCommand(false));
        const bool eqImportStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
        const auto savedDocument = juce::JSON::parse(saved);
        check("imported EQ worker saves exact ordered slot states and recovers child", eqImportStopped && child.snapshot().cleanupComplete
            && hasSessionSlots(savedDocument) && hasSessionSlots(state)
            && juce::JSON::toString(savedDocument["lanes"][0]["slots"]) == juce::JSON::toString(state["lanes"][0]["slots"]));
        importClient.close(); if (process) CloseHandle(process);
    }
    {
        for(const auto* id:{"low-q-shelf","high-q-shelf"})
        {
            const juce::String shelfText=juce::String("Preamp: -6 dB\nFilter 1: ON ")+(juce::String(id)=="low-q-shelf"?"LSC":"HSC")+" Fc 1000 Hz Gain 6 dB Q 1.5\n";
            juce::String shelfCaptureError;const auto state=makeEqTextSession(shelfText.toStdString(),"Imported Q shelf",shelfCaptureError);
            const auto sourceFile=directory.getChildFile(juce::String(id)+".aura"),savedFile=directory.getChildFile(juce::String(id)+"-saved.aura");
            const bool written=hasSessionSlots(state, 0, 2) && shelfCaptureError.isEmpty() && state["lanes"][0]["slots"].size()==2
                && state["lanes"][0]["slots"][1]["builtin"].toString()==id && sourceFile.replaceWithText(juce::JSON::toString(state));
            check((juce::String(id)+" imported worker input preserves front preamp and Q shelf").toRawUTF8(),written);
            transport::WorkerProcess child;
            const bool up=written && child.launch(executable.getFullPathName().toWideCharPointer(),sourceFile.getFullPathName().toWideCharPointer(),
                transport::WorkerProcess::Kind::graph,10000,savedFile.getFullPathName().toWideCharPointer(),48000)
                && await([&]{return child.poll().phase==transport::WorkerProcess::Phase::ready;},10000);
            check((juce::String(id)+" actual owned worker prepares zero PDC").toRawUTF8(),up && child.snapshot().latencyFrames==0);
            bool pcm=up;uint64_t shelfLate=0;double difference=0;
            for(uint64_t block=1;pcm && block<=16;++block)
            {
                transport::Packet input{},output{};input.sequence=block;input.count=transport::frames;
                for(size_t frame=0;frame<transport::frames;++frame){input.audio[0][frame]=float(.01*std::sin(2*juce::MathConstants<double>::pi*1000*((block-1)*transport::frames+frame)/48000));input.audio[1][frame]=-2*input.audio[0][frame];}
                pcm=transport::push(child.channel()->input,input) && await([&]{return transport::renderAt(child.channel()->output,block,output,shelfLate);})
                    && output.count==input.count && !output.flags && !shelfLate;
                for(size_t frame=0;frame<transport::frames && pcm;++frame){pcm &= std::isfinite(output.audio[0][frame]) && std::isfinite(output.audio[1][frame])
                    && std::abs(output.audio[1][frame]+2*output.audio[0][frame])<1e-6;difference+=std::abs(output.audio[0][frame]-input.audio[0][frame]);}
            }
            check((juce::String(id)+" actual worker emits changed finite linked stereo PCM").toRawUTF8(),pcm && difference>.01);
            const bool shelfStopped=child.stop();allRecovered &= child.snapshot().cleanupComplete;
            const auto savedDocument = juce::JSON::parse(savedFile);
            check((juce::String(id)+" actual worker saves exact native state and recovers").toRawUTF8(),shelfStopped && child.snapshot().cleanupComplete
                && hasSessionSlots(savedDocument) && hasSessionSlots(state)
                && juce::JSON::toString(savedDocument["lanes"][0]["slots"])==juce::JSON::toString(state["lanes"][0]["slots"])
                && savedDocument["eqTextImport"]["sourceText"].toString()==shelfText);
        }
    }
    {
        PluginLibrary limiterLibrary; ProcessGraph limiterGraph; limiterGraph.protection=false;
        limiterGraph.master.slots.push_back(limiterLibrary.builtin("peak-limiter"));
        juce::String limiterCaptureError; const auto limiterState=limiterGraph.session(&limiterCaptureError);
        const auto limiterSource=directory.getChildFile("peak-limiter.aura"),limiterSaved=directory.getChildFile("peak-limiter-saved.aura");
        const bool limiterWritten=limiterCaptureError.isEmpty() && limiterSource.replaceWithText(juce::JSON::toString(limiterState));
        check("limiter serializes native MASTER slot for actual worker",limiterWritten);
        transport::WorkerProcess child;
        const bool up=limiterWritten && child.launch(executable.getFullPathName().toWideCharPointer(),limiterSource.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph,10000,limiterSaved.getFullPathName().toWideCharPointer(),48000)
            && await([&]{return child.poll().phase==transport::WorkerProcess::Phase::ready;},10000);
        HANDLE process=up?OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,child.snapshot().processId):nullptr;
        bool limiterMember=false;WorkerControlClient limiterClient;
        const bool limiterAttached=process && !child.queryJobMembership(process,limiterMember) && limiterMember
            && limiterClient.attachVerified(child.mappingName()+L"-Control",GetCurrentProcessId(),child.snapshot().processId,process)
            && await([&]{limiterClient.poll();return limiterClient.current();});
        check("actual limiter worker declares fixed lookahead PDC",limiterAttached && child.snapshot().latencyFrames==144);
        auto limiterEditorCommand=[&](bool open)
        {
            const auto began = GetTickCount64();
            const bool result = limiterAttached && limiterClient.send({0,control::Op::editor,control::masterLane,0,open?1.:0.})
                && await([&]{limiterClient.poll();return limiterClient.pendingCount()==0;}) && limiterClient.lastError().isEmpty();
            observeLifecycle("limiter", open ? "open" : "close", child, limiterClient, process, began, limiterSaved, control::masterLane)->setProperty("operationSucceeded", result);
            return result;
        };
        check("actual limiter worker native controls open",limiterEditorCommand(true));
        bool limiterPcm=up;uint64_t limiterLate=0;double limiterMax=0;
        for(uint64_t block=1;limiterPcm && block<=16;++block)
        {
            transport::Packet input{},output{};input.sequence=block;input.count=transport::frames;
            input.audio[0].fill(2);input.audio[1].fill(-1);
            limiterPcm=transport::push(child.channel()->input,input)
                && await([&]{return transport::renderAt(child.channel()->output,block,output,limiterLate);})
                && output.count==input.count && !output.flags && !limiterLate;
            for(size_t frame=0;frame<transport::frames && limiterPcm;++frame)
            {
                const auto age=(block-1)*transport::frames+frame;
                limiterPcm &= std::isfinite(output.audio[0][frame]) && std::isfinite(output.audio[1][frame])
                    && std::abs(output.audio[0][frame])<=std::pow(10.,-1./20.)+1e-6
                    && std::abs(output.audio[0][frame]+2*output.audio[1][frame])<=1e-6;
                if(age<144)limiterPcm &= output.audio[0][frame]==0 && output.audio[1][frame]==0;
                else limiterMax=std::max(limiterMax,std::abs(double(output.audio[0][frame])));
            }
        }
        check("actual worker limits hot stereo with linked gain and exact initial delay",limiterPcm && limiterMax>.1);
        check("actual limiter worker editor closes",limiterEditorCommand(false));
        const auto limiterStopBegan=GetTickCount64();
        const bool limiterStopped=child.stop();allRecovered &= child.snapshot().cleanupComplete;
        observeLifecycle("limiter", "stop", child, limiterClient, process, limiterStopBegan, limiterSaved, control::masterLane)->setProperty("operationSucceeded", limiterStopped);
        const auto limiterSavedDocument = juce::JSON::parse(limiterSaved);
        check("actual limiter worker saves exact state and releases owned child",limiterStopped && child.snapshot().cleanupComplete
            && hasSessionSlots(limiterSavedDocument, control::masterLane) && hasSessionSlots(limiterState, control::masterLane)
            && limiterSavedDocument["master"]["slots"][0]["state"]==limiterState["master"]["slots"][0]["state"]);
        limiterClient.close();if(process)CloseHandle(process);
    }
    #if defined(AURA_CONTROL_FORMAT_FIXTURES)
    const juce::File build(AURA_CONTROL_FIXTURE_ROOT);
    const std::array<juce::File, 3> fixtures{
        build.getChildFile("AuraProbe_artefacts/Release/VST3/Aura Probe.vst3"),
        build.getChildFile("AuraProbe_artefacts/Release/LV2/Aura Probe.lv2"),
        build.getChildFile("Release/AuraClapProbe.clap")};
    for (size_t format = 0; format < fixtures.size(); ++format)
    {
        PluginLibrary fixtureLibrary; ProcessGraph graph; graph.protection = false;
        const auto descriptions = fixtureLibrary.scan(fixtures[format]);
        bool found = false;
        for (const auto& description : descriptions)
        {
            if (description.name.contains("Mono")) continue;
            auto slot = fixtureLibrary.create(description, 48000, 256, fixtures[format].getFullPathName());
            if (slot && slot->processor) { graph.lanes[0]->slots.push_back(std::move(slot)); found = true; break; }
        }
        const auto file = directory.getChildFile("editor-format-" + juce::String(int(format)) + ".aura");
        error.clear(); const auto state = graph.session(&error);
        check("controlled multi-format editor session is saved", found && error.isEmpty() && file.replaceWithText(juce::JSON::toString(state)));
        transport::WorkerProcess fixtureWorker;
        const auto formatSaved = directory.getChildFile("saved-format-" + juce::String(int(format)) + ".aura");
        bool success = found && fixtureWorker.launch(std::wstring(executable.getFullPathName().toWideCharPointer()), std::wstring(file.getFullPathName().toWideCharPointer()),
            transport::WorkerProcess::Kind::graph, 10000, formatSaved.getFullPathName().toWideCharPointer())
            && await([&] { return fixtureWorker.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE fixtureProcess = success ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fixtureWorker.snapshot().processId) : nullptr;
        bool fixtureMember = false; WorkerControlClient fixtureClient;
        success &= fixtureProcess && !fixtureWorker.queryJobMembership(fixtureProcess, fixtureMember) && fixtureMember
            && fixtureClient.attachVerified(fixtureWorker.mappingName() + L"-Control", GetCurrentProcessId(), fixtureWorker.snapshot().processId, fixtureProcess)
            && await([&] { fixtureClient.poll(); return fixtureClient.current(); });
        check("actual format worker control handshake succeeds", success);
        auto editorCommand = [&](double value)
        {
            return success && fixtureClient.send({0, control::Op::editor, 0, 0, value})
                && await([&] { fixtureClient.poll(); return fixtureClient.pendingCount() == 0; }) && fixtureClient.lastError().isEmpty();
        };
        check("actual format editor opens in its DSP worker", editorCommand(1) && (fixtureClient.snapshot().lanes[0].slots[0].flags & 4));
        transport::Packet input{}, output{}; input.sequence = 1; input.count = transport::frames;
        for (auto& channel : input.audio) channel.fill(.2f);
        uint64_t formatLate = 0;
        const bool processed = success && transport::push(fixtureWorker.channel()->input, input)
            && await([&] { return transport::renderAt(fixtureWorker.channel()->output, 1, output, formatLate); });
        check("format fixture processes while editor is open", processed && output.count == transport::frames
            && std::abs(output.audio[0][255] - .1f) < 2e-6 && std::abs(output.audio[1][255] - .1f) < 2e-6);
        check("format editor closes and can reopen", editorCommand(0) && !(fixtureClient.snapshot().lanes[0].slots[0].flags & 4) && editorCommand(1));
        const bool reclaimed = fixtureWorker.stop();
        allRecovered &= fixtureWorker.snapshot().cleanupComplete;
        check("format worker stops cooperatively with live editor", reclaimed && fixtureWorker.snapshot().cleanupComplete
            && !fixtureWorker.snapshot().forced && fixtureWorker.snapshot().exitCodeValid && fixtureWorker.snapshot().exitCode == 0
            && fixtureProcess && WaitForSingleObject(fixtureProcess, 0) == WAIT_OBJECT_0);
        fixtureClient.close(); if (fixtureProcess) CloseHandle(fixtureProcess);
        check("format worker snapshot preserves real plugin state", hasSessionSlots(juce::JSON::parse(formatSaved)));
        check("fresh format worker restores exported plugin audio", reloadAudio(formatSaved, .1f, .1f));
        if (format == 2)
        {
            const auto pendingSaved = directory.getChildFile("saved-pending-clap.aura");
            check("last generic-editor CLAP parameter is flushed before stopped save", WorkerShutdownTests::lastClapParameter(file, pendingSaved));
            check("fresh CLAP worker restores the final unprocessed parameter edit", reloadAudio(pendingSaved, .32f, .32f));
        }
    }
    #endif
    {
        ProcessGraph graph;graph.protection=false;auto slot=library.builtin("dynamic-eq");
        auto* processor=dynamic_cast<DynamicEqProcessor*>(slot->processor.get());
        bool success=processor&&processor->setParameterPlain("rangeDb",12)&&processor->setParameterPlain("thresholdDb",-60)
            &&processor->setParameterPlain("attackMs",.1f)&&processor->setParameterPlain("outputTrimDb",-3)&&processor->setParameterPlain("detectorMode",1);
        const auto wanted=processor?processor->settings():DynamicEqProcessor::Settings{};
        graph.lanes[0]->slots.push_back(std::move(slot));
        graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        const auto file=directory.getChildFile("dynamic-eq.aura"),saved=directory.getChildFile("dynamic-eq-saved.aura");
        error.clear();success=success&&file.replaceWithText(juce::JSON::toString(graph.session(&error)))&&error.isEmpty();
        transport::WorkerProcess child;
        success=success&&child.launch(executable.getFullPathName().toWideCharPointer(),file.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph,10000,saved.getFullPathName().toWideCharPointer())
            &&await([&]{return child.poll().phase==transport::WorkerProcess::Phase::ready;},10000);
        HANDLE process=success?OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,child.snapshot().processId):nullptr;
        WorkerControlClient client;
        success=success&&process&&client.attachVerified(child.mappingName()+L"-Control",GetCurrentProcessId(),child.snapshot().processId,process)
            &&await([&]{client.poll();return client.current();});
        check("actual dynamic EQ worker prepares zero declared latency and honest IIR history",success&&client.snapshot().latency==0
            &&child.channel()->historyKind==transport::HistoryKind::unknown);
        juce::Component editorParent;editorParent.setSize(1040,720);editorParent.addToDesktop(0);
        NativeAuthoringHost editorHost;
        const auto awaitSurface=[&](auto predicate)
        {
            const auto deadline=GetTickCount64()+5000;MSG message{};
            while(!predicate()&&GetTickCount64()<deadline)
            {
                while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
                {if(message.message==WM_QUIT){PostQuitMessage(int(message.wParam));break;}TranslateMessage(&message);DispatchMessageW(&message);}
                Sleep(1);
            }
            return predicate();
        };
        const bool bound=success&&editorHost.create(editorParent)&&client.bindEditorHost(editorHost.editorDescription());
        if(bound)editorHost.place(editorParent,{0,0,1004,420});
        const auto switchEditor=[&](uint32_t index)
        {
            return bound&&client.send({0,control::Op::editor,0,index,1})&&awaitSurface([&]
            {
                client.poll();const auto& surface=client.snapshot().editor;
                return client.pendingCount()==0&&surface.lane==0&&surface.slot==index
                    &&editorHost.accepts(surface,child.snapshot().processId);
            })&&client.lastError().isEmpty()&&process&&WaitForSingleObject(process,0)==WAIT_TIMEOUT;
        };
        const bool opened=switchEditor(0);
        check("actual dynamic EQ worker opens its native graph instrument",opened&&(client.snapshot().lanes[0].slots[0].flags&4));
        check("actual machine navigation binds one exact native cabinet host",bound&&opened);
        DynamicEqProcessor reference;reference.setParameterPlain("rangeDb",12);reference.setParameterPlain("thresholdDb",-60);
        reference.setParameterPlain("attackMs",.1f);reference.setParameterPlain("outputTrimDb",-3);reference.setParameterPlain("detectorMode",1);reference.prepareToPlay(48000,transport::frames);
        juce::AudioBuffer<float> referenceAudio(2,int(transport::frames));juce::MidiBuffer midi;
        transport::Packet input{},output{};uint64_t late=0;double worst=0;
        for(uint64_t part=1;success&&part<=64;++part)
        {
            if(part==24)check("same worker directly replaces embedded DEQ with next machine",switchEditor(1));
            if(part==40)check("same worker directly returns to embedded DEQ without reprepare",switchEditor(0));
            input={};input.sequence=part;input.count=transport::frames;
            for(std::size_t n=0;n<transport::frames;++n)for(int channel=0;channel<2;++channel)
            {
                const float sample=float(.25*std::sin(2*juce::MathConstants<double>::pi*((part-1)*transport::frames+n)/48));
                input.audio[std::size_t(channel)][n]=sample;referenceAudio.setSample(channel,int(n),sample);
            }
            reference.processBlock(referenceAudio,midi);
            success=transport::push(child.channel()->input,input)&&await([&]{return transport::renderAt(child.channel()->output,part,output,late);});
            if(success)for(std::size_t n=0;n<transport::frames;++n)for(int channel=0;channel<2;++channel)
                worst=std::max(worst,std::abs(double(output.audio[std::size_t(channel)][n])-referenceAudio.getSample(channel,int(n))));
        }
        check("actual dynamic EQ worker PCM matches same configured standalone processor with editor open",success&&worst<2e-6&&reference.sourceReductionDb()>11.9f);
        const auto stopped=GetTickCount64();observeLifecycle("dynamic-eq","before-stop",child,client,process,stopped,saved);
        const bool reclaimed=child.stop();allRecovered&=child.snapshot().cleanupComplete;
        observeLifecycle("dynamic-eq","stop",child,client,process,stopped,saved)->setProperty("stopReturned",reclaimed);
        check("dynamic EQ worker saves and naturally reclaims native editor",reclaimed&&child.snapshot().cleanupComplete
            &&!child.snapshot().forced&&child.snapshot().exitCodeValid&&child.snapshot().exitCode==0);
        client.close();if(process)CloseHandle(process);
        ProcessGraph recalled;const auto restored=recalled.loadSession(juce::JSON::parse(saved),library);
        auto* loaded=recalled.lanes[0]->slots.empty()?nullptr:dynamic_cast<DynamicEqProcessor*>(recalled.lanes[0]->slots[0]->processor.get());
        check("dynamic EQ actual worker save preserves all target parameters",restored.isEmpty()&&!recalled.hasMissing()&&loaded&&loaded->settings()==wanted);
        const float trimmedDc=float(.2*std::pow(10.,-3./20));
        check("fresh DSP worker restores saved dynamic EQ and explicit output level",reloadAudio(saved,trimmedDc,trimmedDc));
    }
    {
        ProcessGraph eqGraph; eqGraph.protection = false;
        auto eqSlot = library.builtin("parametric-eq"); auto* eq = dynamic_cast<ParametricEqProcessor*>(eqSlot->processor.get());
        const bool configured = eq && eq->setParameterPlain("band1Gain", -6);
        eqGraph.lanes[0]->slots.push_back(std::move(eqSlot));
        const auto file = directory.getChildFile("parametric-eq.aura"), saved = directory.getChildFile("parametric-eq-saved.aura");
        error.clear(); const auto document = eqGraph.session(&error);
        bool success = configured && error.isEmpty() && file.replaceWithText(juce::JSON::toString(document));
        transport::WorkerProcess eqWorker;
        success = success && eqWorker.launch(executable.getFullPathName().toWideCharPointer(), file.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer())
            && await([&] { return eqWorker.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE process = success ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, eqWorker.snapshot().processId) : nullptr;
        bool eqMember = false; WorkerControlClient eqClient;
        success &= process && !eqWorker.queryJobMembership(process, eqMember) && eqMember
            && eqClient.attachVerified(eqWorker.mappingName() + L"-Control", GetCurrentProcessId(), eqWorker.snapshot().processId, process)
            && await([&] { eqClient.poll(); return eqClient.current(); });
        check("system DSP worker loads real zero-latency EQ with unknown IIR history", success && eqClient.snapshot().latency == 0
            && eqWorker.channel()->historyKind == transport::HistoryKind::unknown);
        const bool editorOpened = success && eqClient.send({0, control::Op::editor, 0, 0, 1})
            && await([&] { eqClient.poll(); return eqClient.pendingCount() == 0; }) && eqClient.lastError().isEmpty();
        check("dedicated EQ editor opens inside actual DSP worker", editorOpened && (eqClient.snapshot().lanes[0].slots[0].flags & 4));
        transport::Packet input{}, output{}; uint64_t eqLate = 0;
        for (uint64_t block = 1; success && block <= 64; ++block)
        {
            input = {}; input.sequence = block; input.count = transport::frames;
            for (auto& channel : input.audio) channel.fill(.2f);
            success = transport::push(eqWorker.channel()->input, input)
                && await([&] { return transport::renderAt(eqWorker.channel()->output, block, output, eqLate); });
        }
        const float expected = .2f * float(std::pow(10.0, -6.0 / 20));
        check("actual EQ worker shelf modifies samples while native editor is open", success
            && std::abs(output.audio[0][255] - expected) < 2e-6 && std::abs(output.audio[1][255] - expected) < 2e-6);
        const auto eqStopStarted = GetTickCount64();
        observeLifecycle("parametric-eq", "before-stop", eqWorker, eqClient, process, eqStopStarted, saved);
        const bool reclaimed = eqWorker.stop(); allRecovered &= eqWorker.snapshot().cleanupComplete;
        observeLifecycle("parametric-eq", "stop", eqWorker, eqClient, process, eqStopStarted, saved)
            ->setProperty("stopReturned", reclaimed);
        check("EQ worker saves and cooperatively reclaims editor and processing", reclaimed && eqWorker.snapshot().cleanupComplete
            && !eqWorker.snapshot().forced && eqWorker.snapshot().exitCodeValid && eqWorker.snapshot().exitCode == 0);
        eqClient.close(); if (process) CloseHandle(process);
        check("fresh system DSP worker restores actual EQ response", reloadAudio(saved, expected, expected));
    }
    {
        ProcessGraph graph; graph.protection = false;
        auto slot = library.builtin("crossfeed"); auto* processor = dynamic_cast<CrossfeedProcessor*>(slot->processor.get());
        const bool configured = processor && processor->setParameterPlain("feed", 20) && processor->setParameterPlain("trimDb", -3);
        graph.lanes[0]->slots.push_back(std::move(slot));
        const auto source = directory.getChildFile("crossfeed.aura"), saved = directory.getChildFile("crossfeed-saved.aura");
        juce::String diagnostic;
        const bool written = configured && source.replaceWithText(juce::JSON::toString(graph.session(&diagnostic))) && diagnostic.isEmpty();
        transport::WorkerProcess child;
        const bool up = written && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer())
            && await([&] { return child.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        check("actual crossfeed worker prepares without added PDC", up && child.snapshot().latencyFrames == 0);
        HANDLE process = up ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
        WorkerControlClient crossfeedClient;
        const bool crossfeedAttached = process && crossfeedClient.attachVerified(child.mappingName() + L"-Control", GetCurrentProcessId(), child.snapshot().processId, process)
            && await([&] { crossfeedClient.poll(); return crossfeedClient.current(); });
        const auto crossfeedOpenBegan = GetTickCount64();
        bool open = crossfeedAttached && crossfeedClient.send({0, control::Op::editor, 0, 0, 1});
        open &= await([&] { crossfeedClient.poll(); return crossfeedClient.pendingCount() == 0; });
        observeLifecycle("crossfeed", "open", child, crossfeedClient, process, crossfeedOpenBegan, saved)->setProperty("operationSucceeded", open);
        check("isolated crossfeed opens actual native editor", open && (crossfeedClient.snapshot().lanes[0].slots[0].flags & 4));
        transport::Packet input{}, output{}; uint64_t crossfeedLate = 0; bool samples = up;
        for (uint64_t block = 1; samples && block <= 16; ++block)
        {
            input = {}; input.sequence = block; input.count = transport::frames;
            input.audio[0].fill(.2f); input.audio[1].fill(0);
            samples = transport::push(child.channel()->input, input)
                && await([&] { return transport::renderAt(child.channel()->output, block, output, crossfeedLate); });
        }
        const float gain = float(std::pow(10., -3. / 20));
        check("actual crossfeed sends filtered delayed opposite channel and retains direct level", samples
            && std::abs(output.audio[0][255] - .16f * gain) < 2e-6f && std::abs(output.audio[1][255] - .04f * gain) < 2e-6f);
        const auto crossfeedStopBegan = GetTickCount64();
        const bool crossfeedStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
        observeLifecycle("crossfeed", "stop", child, crossfeedClient, process, crossfeedStopBegan, saved)->setProperty("operationSucceeded", crossfeedStopped);
        check("crossfeed worker saves and reclaims native editor", crossfeedStopped && child.snapshot().cleanupComplete && !child.snapshot().forced
            && child.snapshot().exitCodeValid && child.snapshot().exitCode == 0);
        crossfeedClient.close(); if (process) CloseHandle(process);
        check("fresh worker restores saved crossfeed state and mono DC gain", reloadAudio(saved, .2f * gain, .2f * gain));
    }
    {
        ProcessGraph graph; const bool configured = configureIr(graph);
        const auto source = directory.getChildFile("matrix-ir-editor.aura"), saved = directory.getChildFile("matrix-ir-editor-saved.aura");
        juce::String captureError; const auto document = graph.session(&captureError);
        const auto authored = juce::JSON::toString(document);
        const bool written = configured && document.isObject() && captureError.isEmpty() && source.replaceWithText(authored);
        check("matrix-ir isolated editor session embeds deterministic original AIR", written
            && hasSessionSlots(document));
        transport::WorkerProcess child;
        const bool irLaunched = written && child.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000);
        const bool irReady = irLaunched && await([&]
        {
            const auto phase = child.poll().phase;
            return phase == transport::WorkerProcess::Phase::ready || phase == transport::WorkerProcess::Phase::failed;
        }, 10000) && child.snapshot().phase == transport::WorkerProcess::Phase::ready;
        check("matrix-ir actual child acknowledges 48000 Hz and 256-frame PDC", irReady
            && child.snapshot().sampleRate == 48000 && child.snapshot().latencyFrames == 256);
        HANDLE process = irReady ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.snapshot().processId) : nullptr;
        bool irMember = false; WorkerControlClient irClient;
        const bool irAttached = process && !child.queryJobMembership(process, irMember) && irMember
            && irClient.attachVerified(child.mappingName() + L"-Control", GetCurrentProcessId(), child.snapshot().processId, process)
            && await([&] { irClient.poll(); return irClient.current(); });
        check("matrix-ir control attaches to exact owned ready child", irAttached
            && irClient.snapshot().laneCount == 1 && irClient.snapshot().lanes[0].slotCount == 1
            && irClient.snapshot().latency == 256 && !(irClient.snapshot().lanes[0].slots[0].flags & 4));
        auto editorCommand = [&](bool visible)
        {
            const auto began = GetTickCount64();
            const bool result = irAttached && irClient.send({0, control::Op::editor, 0, 0, visible ? 1. : 0.})
                && await([&] { irClient.poll(); return irClient.pendingCount() == 0; }) && irClient.lastError().isEmpty()
                && bool(irClient.snapshot().lanes[0].slots[0].flags & 4) == visible;
            observeLifecycle("matrix-ir", visible ? "open" : "close", child, irClient, process, began, saved)->setProperty("operationSucceeded", result);
            return result;
        };
        size_t offset = 0; uint64_t irSequence = 0, dropped = 0; double pcmError = 0; bool audioValid = irReady;
        auto signal = [](size_t frame, size_t channel)
        {
            // Different finite, nonconstant channels expose history resets,
            // cross-channel leakage and an incorrect delay at editor boundaries.
            return float(int((frame * (channel ? 11 : 7) + (channel ? 5 : 3)) % 37) - 18) / 100.f;
        };
        auto samples = [&](size_t count)
        {
            const auto end = offset + count;
            const uint32_t sizes[] = {64, 7, 17, 256, 31}; size_t block = 0;
            while (audioValid && offset < end)
            {
                transport::Packet input{}, output{}; input.sequence = ++irSequence;
                input.count = uint32_t(std::min(size_t(sizes[block++ % 5]), end - offset));
                for (uint32_t i = 0; i < input.count; ++i)
                    for (size_t channel = 0; channel < 2; ++channel) input.audio[channel][i] = signal(offset + i, channel);
                audioValid = transport::push(child.channel()->input, input)
                    && await([&] { return transport::renderAt(child.channel()->output, irSequence, output, dropped); })
                    && output.sequence == irSequence && output.count == input.count && !output.flags && !dropped;
                for (uint32_t i = 0; audioValid && i < output.count; ++i)
                    for (size_t channel = 0; channel < 2; ++channel)
                    {
                        const auto frame = offset + i;
                        const float expected = frame < 256 ? 0.f : (channel ? .25f : .5f) * signal(frame - 256, channel);
                        const auto value = double(output.audio[channel][i]);
                        audioValid &= std::isfinite(value);
                        pcmError = std::max(pcmError, std::abs(value - expected));
                    }
                if (audioValid) offset += output.count;
            }
            return audioValid && offset == end && pcmError <= 2e-6;
        };
        // Preserve one stream across all commands; opening the editor occurs
        // before the first delayed output, so an accidental DSP reset is visible.
        const bool beforeOpen = samples(64);
        const bool opened = editorCommand(true);
        check("matrix-ir real child acknowledges visible native editor", opened);
        check("matrix-ir child retains finite delayed diagonal PCM while editor is open", beforeOpen && opened && samples(768));
        const bool closed = editorCommand(false);
        check("matrix-ir real child close acknowledges hidden editor without interrupting PCM", closed && samples(384));
        const bool reopened = editorCommand(true);
        check("matrix-ir real child reopens editor while original PCM history continues", reopened && samples(768));
        const bool finalClosed = editorCommand(false);
        check("matrix-ir final close retains original PCM and control parameters", finalClosed && samples(384)
            && irClient.snapshot().lanes[0].gainDb == 0 && irClient.snapshot().lanes[0].pan == 0
            && irClient.snapshot().lanes[0].flags == 0 && !(irClient.snapshot().lanes[0].slots[0].flags & 1));
        maximumError = std::max(maximumError, pcmError);
        const auto irStopBegan = GetTickCount64();
        const bool irStopped = child.stop(); allRecovered &= child.snapshot().cleanupComplete;
        observeLifecycle("matrix-ir", "stop", child, irClient, process, irStopBegan, saved)->setProperty("operationSucceeded", irStopped);
        check("matrix-ir editor child stops cooperatively and exact process exits", irStopped && child.snapshot().cleanupComplete
            && !child.snapshot().forced && child.snapshot().exitCodeValid && child.snapshot().exitCode == 0
            && process && WaitForSingleObject(process, 0) == WAIT_OBJECT_0);
        irClient.poll(); check("matrix-ir irStopped child cannot retain live editor controls", !irClient.current());
        irClient.close(); if (process) CloseHandle(process);
        const auto savedDocument = juce::JSON::parse(saved);
        auto expectedSaved = juce::JSON::parse(authored);
        // Worker preparation records its selected integer device clock. The
        // authored 48000.0 and saved 48000 are the same rate, not an IR edit.
        if (auto* audio = expectedSaved["audio"].getDynamicObject()) audio->setProperty("rate", 48000);
        check("matrix-ir read-only worker editor preserves exact original AIR and all saved parameters", hasSessionSlots(savedDocument) && hasSessionSlots(document)
            && savedDocument["lanes"][0]["slots"][0]["state"].toString() == document["lanes"][0]["slots"][0]["state"].toString()
            && double(savedDocument["audio"]["rate"]) == double(document["audio"]["rate"])
            && juce::JSON::toString(savedDocument) == juce::JSON::toString(expectedSaved) && source.loadFileAsString() == authored);
    }
    auto* result = new juce::DynamicObject(); result->setProperty("suite", "actual isolated worker mixer and editor");
    result->setProperty("count", cases.size()); result->setProperty("failed", failures); result->setProperty("cases", juce::var(cases));
    result->setProperty("maxSampleError", maximumError); result->setProperty("hardwareStreamsStarted", false);
    result->setProperty("savedTrimDb", trimDb); result->setProperty("expectedWetLevel", wetLevel);
    result->setProperty("initialReadiness", juce::var(readiness));
    result->setProperty("lifecycle", juce::var(lifecycle));
    result->setProperty("scheduling", juce::var(schedulingDiagnostics)); result->setProperty("loudness", loudnessDiagnostics);
    result->setProperty("compressorFailure",compressorDiagnostics);
    result->setProperty("allRecovered", allRecovered); return juce::var(result);
}
}

namespace aura
{
juce::var runSignalMeterCadenceTests(const juce::File& executable, const juce::File& evidence, const juce::File& workerExecutable)
{
    evidence.createDirectory();juce::Array<juce::var> cases;int failed=0;
    const auto check=[&](const char* name,bool passed)
    {auto* row=new juce::DynamicObject();row->setProperty("name",name);row->setProperty("passed",passed);cases.add(juce::var(row));failed+=!passed;};
    const auto wait=[](const std::function<bool()>& done,DWORD budget=4000)
    {const auto deadline=GetTickCount64()+budget;while(!done()){if(GetTickCount64()>=deadline)return false;Sleep(1);}return true;};
    PluginLibrary library;ProcessGraph graph;graph.protection=false;graph.lanes[0]->slots.push_back(library.builtin("Trim"));
    juce::String error;const auto scene=graph.session(&error);const auto session=evidence.getChildFile("meter-chain.aura");
    const bool saved=error.isEmpty() && session.replaceWithText(juce::JSON::toString(scene));
    transport::WorkerProcess worker;
    const bool launched=saved && worker.launch(workerExecutable.getFullPathName().toWideCharPointer(),session.getFullPathName().toWideCharPointer(),
        transport::WorkerProcess::Kind::graph,10000,evidence.getChildFile("worker-session.aura").getFullPathName().toWideCharPointer());
    const bool ready=launched && wait([&]{const auto state=worker.poll();return state.phase==transport::WorkerProcess::Phase::ready || state.phase==transport::WorkerProcess::Phase::failed;},12000)
        && worker.snapshot().phase==transport::WorkerProcess::Phase::ready;
    check("actual isolated worker prepares the unchanged gain scene",ready);
    HANDLE exact=ready?OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,worker.snapshot().processId):nullptr;
    bool member=false;check("measurement retains the exact live owned worker handle",exact && !worker.queryJobMembership(exact,member) && member);
    auto adoptionView=std::make_unique<SystemControlView>(false);adoptionView->stopTimer();
    adoptionView->preferencesFile=evidence.getChildFile("control-settings.json");adoptionView->stateRoot=evidence;
    adoptionView->routeDirectory=evidence;adoptionView->session=session;adoptionView->recentSessions.clear();
    adoptionView->observed.phase=RouteProcess::Phase::active;adoptionView->observed.processId=GetCurrentProcessId();
    adoptionView->observed.cleanupComplete=false;adoptionView->observed.ownerCreated=nativeProcessCreation(GetCurrentProcess());
    // Actual owned worker and capture; router admission is an explicit offline UI fixture.
    auto& client=adoptionView->controls;
    const bool attached=exact && client.attachVerified(worker.mappingName()+L"-Control",GetCurrentProcessId(),worker.snapshot().processId,exact);
    uint64_t sequence=0,dropped=0,blocks=0;double maximumPcmError=0;
    const auto process=[&](float expected, float stimulus=.1f)
    {
        if(!ready || !worker.channel())return false;
        transport::Packet input{},output{};input.sequence=++sequence;input.count=transport::frames;
        for(auto& channel:input.audio)channel.fill(stimulus);
        if(!transport::push(worker.channel()->input,input))return false;
        if(worker.inputReadyEvent())SetEvent(worker.inputReadyEvent());
        if(!wait([&]{return transport::renderAt(worker.channel()->output,input.sequence,output,dropped);},2000)
            || output.count!=input.count || output.flags)return false;
        for(const auto& channel:output.audio)for(float value:channel)
        {if(!std::isfinite(value))return false;maximumPcmError=std::max(maximumPcmError,std::abs(double(value)-expected));}
        ++blocks;return true;
    };
    bool pcm=ready;
    for(int n=0;n<12 && pcm;++n){pcm=process(.1f);client.poll();}
    const bool current=attached && wait([&]{client.poll();return client.current();});
    check("actual worker publishes current original-layout control snapshots",current);
    const auto cpuTicks=[&]
    {FILETIME created{},exit{},kernel{},user{};if(!exact || !GetProcessTimes(exact,&created,&exit,&kernel,&user))return uint64_t(0);
     return ((uint64_t(kernel.dwHighDateTime)<<32)|kernel.dwLowDateTime)+((uint64_t(user.dwHighDateTime)<<32)|user.dwLowDateTime);};
    const auto cpuBefore=cpuTicks();const auto began=juce::Time::getMillisecondCounterHiRes();auto nextPoll=began;auto revision=client.snapshot().revision;
    juce::Array<juce::var> intervals;double lastNew=0;int updates=0,fresh=0;double maximumGap=0;
    while(current && pcm && juce::Time::getMillisecondCounterHiRes()-began<2200)
    {
        pcm=process(.1f);const auto now=juce::Time::getMillisecondCounterHiRes();
        if(now>=nextPoll)
        {
            client.poll();nextPoll=juce::jmax(nextPoll+1000.0/60.0,now);
            if(client.snapshot().revision!=revision)
            {
                revision=client.snapshot().revision;++updates;fresh+=control::signalPeaksCurrent(client.snapshot());
                if(lastNew){const auto interval=double(now-lastNew);intervals.add(interval);maximumGap=std::max(maximumGap,interval);}lastNew=now;
            }
        }
        Sleep(1);
    }
    const auto elapsed=juce::Time::getMillisecondCounterHiRes()-began;const auto cpuAfter=cpuTicks();const double rate=elapsed?double(updates)*1000.0/double(elapsed):0;
    const double cpu=elapsed?double(cpuAfter-cpuBefore)/10000.0/double(elapsed)*100.0:0;
    const bool baseline=workerExecutable!=executable;
    check("actual PCM is unchanged during sustained meter delivery",pcm && blocks>50 && !dropped && maximumPcmError<2e-6);
    check("live meter observations advance at the declared cadence",updates>=(baseline?10:80) && rate>=(baseline?5.0:40.0));
    check("received advancing observations carry current DSP completion",fresh==updates && updates>0);
    // Deliberately pause the sole consumer while audio keeps processing.
    const auto pauseAt=GetTickCount64();while(pcm && GetTickCount64()-pauseAt<250){pcm=process(.1f);Sleep(1);}
    bool sent=current;
    for(const auto& command:std::array<control::Command,4>{{
        {0,control::Op::gainDb,control::masterLane,0,-3},{0,control::Op::sourceGainDb,control::masterLane,0,-2},
        {0,control::Op::nodeGainDb,0,0,-1},{0,control::Op::pan,0,0,0}}}) sent=client.send(command)&&sent;
    Sleep(120);client.poll();
    check("four command acknowledgements survive telemetry backpressure in order",sent && !client.pendingCount() && client.lastError().isEmpty()
        && client.snapshot().lanes[control::masterLane].gainDb==-3 && client.snapshot().sourceGainDb==-2 && client.snapshot().lanes[0].slots[0].gainDb==-1);
    const float target=.1f*juce::Decibels::decibelsToGain(-6.f);
    maximumPcmError=0;for(int n=0;n<24 && pcm;++n)pcm=process(n<12?0.f:target);
    // Ramp blocks above are intentionally excluded from the settled error.
    maximumPcmError=0;for(int n=0;n<8 && pcm;++n)pcm=process(target);
    check("acknowledged gain commands still reach settled real graph PCM",pcm && maximumPcmError<2e-6);
    wait([&]{client.poll();return client.snapshot().processingTime.blocks>=blocks;});const auto completion=client.snapshot().processingTime.completedQpc;const auto beforeStallRevision=client.snapshot().revision;
    const auto stallAt=GetTickCount64();while(GetTickCount64()-stallAt<420){client.poll();Sleep(16);}
    check("new telemetry cannot keep a stalled audio peak falsely current",client.current() && client.snapshot().revision>beforeStallRevision
        && client.snapshot().processingTime.completedQpc==completion && !control::signalPeaksCurrent(client.snapshot()));
    if(current && pcm)
    {
        const auto save=[&](bool exporting)
        {
            client.poll();adoptionView->requestLiveSave(exporting);const bool queued=client.savePending();
            const bool done=queued && wait([&]{if(client.savePending())(void)process(target);client.poll();return !client.savePending();});
            return done && client.saveResult().phase==WorkerControlClient::SavePhase::succeeded;
        };
        const bool captured=save(false);const auto first=client.saveResult();
        const auto file=liveSessionFile(evidence,first.sequence);const auto previous=adoptionView->session;
        check("real worker save produces its own verified receipt before UI adoption",captured
            && readLiveSessionReceipt(file,first.sequence,first.workerPid,first.workerCreated));
        Sleep(1600);const bool expired=!client.current();const bool early=adoptionView->acceptLiveSession();
        check("successful capture is deferred rather than consumed when telemetry expires",expired && !early
            && adoptionView->handledSaveSequence!=first.sequence && adoptionView->session==previous);
        const bool refreshed=wait([&]{client.poll();return client.current();});
        check("same worker fresh telemetry permits the exact previously confirmed capture",refreshed && adoptionView->acceptLiveSession()
            && adoptionView->session==file && adoptionView->handledSaveSequence==first.sequence && !adoptionView->acceptLiveSession());
        const bool secondSaved=save(false);const auto second=client.saveResult();const auto beforeTerminal=adoptionView->session;
        adoptionView->closing=true;const bool terminal=adoptionView->acceptLiveSession();adoptionView->closing=false;client.poll();
        check("explicit close rejection stays terminal despite later fresh telemetry",secondSaved && !terminal && adoptionView->handledSaveSequence==second.sequence
            && !adoptionView->acceptLiveSession() && adoptionView->session==beforeTerminal);
        const bool exported=save(true);const auto exporting=client.saveResult();Sleep(1600);
        const bool exportDeferred=!client.current() && !adoptionView->acceptLiveSession();
        check("expired telemetry retains an awaiting export and its confirmed capture identity",exported && exportDeferred
            && adoptionView->liveSessionExport && adoptionView->liveSessionExport->captured==juce::File()
            && adoptionView->liveSessionExport->save.sequence==exporting.sequence && adoptionView->handledSaveSequence!=exporting.sequence);
        const bool exportFresh=wait([&]{client.poll();return client.current();});
        check("fresh telemetry freezes the exact deferred export without opening a picker",exportFresh && adoptionView->acceptLiveSession()
            && adoptionView->liveSessionExport && adoptionView->liveSessionExport->captured==liveSessionFile(evidence,exporting.sequence)
            && adoptionView->liveSessionExport->bytes.getSize()>0 && !adoptionView->liveExportChooser);
        adoptionView->cancelSessionExport();
        // A blocked export must have an explicit escape that leaves this exact
        // worker and the previously selected session alone. Do not expire or
        // forge an ACK to make navigation available.
        const bool cancellableSave=save(true);const auto cancellable=client.saveResult();
        const auto selectedBeforeCancel=adoptionView->session;
        Sleep(1600);const bool cancelDeferred=!client.current() && !adoptionView->acceptLiveSession();
        adoptionView->setSize(1040,720);adoptionView->updateControls();
        adoptionView->requestWorkspaceAccessory(SystemControlView::WorkspaceAccessory::status);
        check("waiting export keeps its snapshot and defers requested status navigation",cancellableSave && cancelDeferred
            && adoptionView->sessionExportPending && adoptionView->workspacePending && !adoptionView->signalInspector);
        check("waiting export offers a visible enabled cancel action in the workspace header",
            adoptionView->programmeActions.isVisible() && adoptionView->programmeActions.isEnabled()
            && adoptionView->programmeActions.getButtonText()==juce::String::fromUTF8("取消另存")
            && adoptionView->programmeActions.getBounds().getBottom()<=64
            && !adoptionView->programmeActions.getBounds().intersects(juce::Rectangle<int>(408,22,200,40))
            && !adoptionView->programmeActions.getBounds().intersects(adoptionView->workspaceMixer.getBounds())
            && !adoptionView->programmeActions.getBounds().intersects(adoptionView->signalButton.getBounds()));
        check("waiting export cancel surface renders",adoptionView->screenshot(evidence.getChildFile("waiting-export-cancel.png")).isEmpty());
        // Exercise the real drawer layout without claiming a vendor editor was opened.
        adoptionView->mixerOpen=true;adoptionView->liveEditorPanel=true;adoptionView->updateControls();
        const auto cancelBounds=adoptionView->programmeActions.getBounds();
        check("waiting export in an editor drawer reserves cancel space without covering another action",
            adoptionView->programmeActions.isVisible() && adoptionView->programmeActions.isEnabled()
            && (!adoptionView->editorReturn.isVisible() || !cancelBounds.intersects(adoptionView->editorReturn.getBounds()))
            && (!adoptionView->liveMachineChoice.isVisible() || !cancelBounds.intersects(adoptionView->liveMachineChoice.getBounds()))
            && (!adoptionView->inspectionReturn.isVisible() || !cancelBounds.intersects(adoptionView->inspectionReturn.getBounds()))
            && (!adoptionView->editorReplace.isVisible() || !cancelBounds.intersects(adoptionView->editorReplace.getBounds())));
        check("waiting export editor-drawer cancel surface renders",adoptionView->screenshot(evidence.getChildFile("waiting-export-editor-cancel.png")).isEmpty());
        adoptionView->liveEditorPanel=false;adoptionView->mixerOpen=false;adoptionView->updateControls();
        adoptionView->programmeActions.onClick();
        const bool explicitlyCancelled=!adoptionView->liveSessionExport && !adoptionView->sessionExportPending;
        check("explicit cancel keeps the prior session and consumes only the exact confirmed capture",explicitlyCancelled
            && adoptionView->session==selectedBeforeCancel && adoptionView->handledSaveSequence==cancellable.sequence
            && adoptionView->handledSavePid==cancellable.workerPid && adoptionView->handledSaveCreated==cancellable.workerCreated
            && !adoptionView->liveExportChooser && exact && WaitForSingleObject(exact,0)==WAIT_TIMEOUT);
        adoptionView->serviceWorkspaceNavigation();adoptionView->updateControls();
        check("cancel resumes the requested status workspace without stopping its worker",explicitlyCancelled
            && !adoptionView->workspacePending && adoptionView->inspection==SystemControlView::Inspection::signal
            && adoptionView->signalInspector && !adoptionView->closing && !adoptionView->stopAfterControls
            && adoptionView->controls.attachedPid()==cancellable.workerPid);
        check("cancel restores the ordinary preset role and status return action",explicitlyCancelled
            && adoptionView->programmeActions.getButtonText()==juce::String::fromUTF8("预设  ▾")
            && !adoptionView->programmeActions.isVisible() && adoptionView->inspectionReturn.isVisible());
        if(!explicitlyCancelled)adoptionView->cancelSessionExport(); // Preserve the baseline failure, then release only its own export.
        adoptionView->hideInspection();adoptionView->workspacePending=false;
        const bool freshAfterCancel=wait([&]{client.poll();return client.current();});
        check("fresh late telemetry cannot adopt the explicitly cancelled export",freshAfterCancel
            && !adoptionView->acceptLiveSession() && adoptionView->session==selectedBeforeCancel && !adoptionView->liveSessionExport);
        client.poll();adoptionView->requestLiveSave(true);const auto pendingCancel=client.saveResult();
        const bool wasPending=client.savePending() && adoptionView->liveSessionExport.has_value();
        adoptionView->updateControls();adoptionView->programmeActions.onClick();
        const bool cancelledBeforeAck=!adoptionView->liveSessionExport && !adoptionView->sessionExportPending;
        const bool lateAck=wait([&]{if(client.savePending())(void)process(target);client.poll();return !client.savePending();});
        check("explicit cancel before the real save ACK rejects its later adoption",wasPending && cancelledBeforeAck && lateAck
            && client.saveResult().phase==WorkerControlClient::SavePhase::succeeded
            && adoptionView->handledSaveSequence==pendingCancel.sequence && !adoptionView->acceptLiveSession()
            && adoptionView->session==selectedBeforeCancel && !adoptionView->liveExportChooser);
        if(!cancelledBeforeAck)adoptionView->cancelSessionExport();
        maximumPcmError=0;for(int n=0;n<8 && pcm;++n)pcm=process(target);
        check("save adoption and export do not alter actual settled graph samples",pcm && maximumPcmError<2e-6);
    }
    if (current && pcm && !baseline)
    {
        maximumPcmError=0;
        pcm=process(.8f*juce::Decibels::decibelsToGain(-6.f),.8f) && pcm;
        for(int n=0;n<4 && pcm;++n) pcm=process(0.f,0.f);
        const bool delivered=wait([&]{client.poll();return client.snapshot().processingTime.blocks>=blocks && client.snapshot().meters.available;});
        const auto& observed=client.snapshot();
        check("actual IPC preserves a between-poll transient separately from current raw silence", delivered && pcm && maximumPcmError<2e-6
            && observed.inputPeak==0 && observed.sourcePeak==0 && observed.outputPeak==0
            && observed.meters.input>.7f && observed.meters.source>.55f
            && observed.meters.slots[0][0]>.45f && observed.meters.output>.3f);
    }
    adoptionView->observed={};adoptionView->closing=false;
    client.close();const bool stopped=worker.stop(3000);
    check("exact owned worker exits normally and releases its job",stopped && !worker.snapshot().forced && worker.snapshot().cleanupComplete
        && exact && WaitForSingleObject(exact,0)==WAIT_OBJECT_0);
    if(exact)CloseHandle(exact);
    auto* result=new juce::DynamicObject();result->setProperty("cases",cases);result->setProperty("failed",failed);
    result->setProperty("baseline",baseline);result->setProperty("workerExecutable",workerExecutable.getFullPathName());
    result->setProperty("workerPid",int(worker.snapshot().processId));result->setProperty("elapsedMs",elapsed);
    result->setProperty("observedUpdates",updates);result->setProperty("freshUpdates",fresh);result->setProperty("observedUpdatesPerSecond",rate);
    result->setProperty("intervalMs",intervals);result->setProperty("maximumGapMs",maximumGap);result->setProperty("workerCpuOneCorePercent",cpu);
    result->setProperty("processedBlocks",juce::int64(blocks));result->setProperty("scope","Actual owned offline DSP worker plus sole desktop control consumer; route-owner active admission is emulated for save adoption. No endpoints/defaults, physical audio, native GUI interaction or presentation-FPS claim.");
    return juce::var(result);
}
}
