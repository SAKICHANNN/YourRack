#pragma once
#include "audio/ListeningEffectNames.h"
#include "audio/PluginLibrary.h"
#include "audio/ProcessGraph.h"
#include "transport/PreparedTopology.h"
#include "transport/WorkerProcess.h"
#include "transport/WorkerControlClient.h"
#include "ui/WorkerMixer.h"
#include "ui/NativeAuthoringHost.h"

namespace aura
{
// Three real, device-free child workers. The images consume the child's exported
// graph, rather than constructing another illustrative route in the renderer.
inline juce::var runPreparedTopologyProbe(const juce::File& executable, const juce::File& directory)
{
    juce::Array<juce::var> checks; int failures = 0; bool visibleWorkerWindowObserved = false;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* entry = new juce::DynamicObject(); entry->setProperty("name", name); entry->setProperty("passed", passed);
        checks.add(juce::var(entry)); failures += !passed;
    };
    const auto await = [](const auto& predicate, DWORD milliseconds = 10000)
    {
        const auto deadline = GetTickCount64() + milliseconds;
        do { if (predicate()) return true; Sleep(2); } while (GetTickCount64() < deadline);
        return predicate();
    };
    for (const int fixture : {0, 1, 2})
    {
        const bool manual = fixture == 0, resident = fixture == 2;
        const auto label = manual ? juce::String("cross-channel-cross-lane")
            : resident ? juce::String("resident-input-send") : juce::String("legacy-disconnected");
        const auto output = directory.getChildFile(label);
        const bool fresh = !output.exists() && output.createDirectory().wasOk();
        check(label + ": fresh owned fixture directory", fresh);
        if (!fresh) continue;
        PluginLibrary library; ProcessGraph graph; graph.addLane();
        if (manual) while (graph.lanes.size() < control::maxLanes) graph.addLane();
        for (auto& lane : graph.lanes)
            for (uint32_t slot = 0; slot < (manual ? control::maxSlots : 1u); ++slot)
                lane->slots.push_back(library.builtin("Trim"));
        if (manual) for (uint32_t slot = 0; slot < control::maxSlots; ++slot)
            graph.master.slots.push_back(library.builtin("Trim"));
        auto expected = graph.routingConnections();
        juce::String residentInput, sourceChannel, destinationChannel, sendMachine, targetInsert;
        const auto customInsertName = juce::String::fromUTF8("耳机补偿");
        if (manual)
        {
            const auto first = graph.lanes[0]->slots[0]->instanceId;
            const auto second = graph.lanes[1]->slots[0]->instanceId;
            expected = {{ProcessGraph::inputMachineId, 0, first, 1, 0},
                        {ProcessGraph::inputMachineId, 1, first, 0, 0},
                        {first, 0, second, 0, 0}, {first, 1, second, 1, 0},
                        {second, 0, ProcessGraph::outputMachineId, 0, 0},
                        {second, 1, ProcessGraph::outputMachineId, 1, 0}};
            check(label + ": genuine arbitrary patch accepted by production graph", graph.setRoutingConnections(expected).isEmpty());
        }
        else if (resident)
        {
            const auto pair = [&](const juce::String& from, const juce::String& to, int port = 0)
            { for (int channel = 0; channel < 2; ++channel) expected.push_back({from,channel,to,channel,port}); };
            sourceChannel = graph.lanes[0]->instanceId; destinationChannel = graph.lanes[1]->instanceId;
            sendMachine = graph.lanes[0]->slots[0]->instanceId; targetInsert = graph.lanes[1]->slots[0]->instanceId;
            auto* name = new juce::DynamicObject;
            name->setProperty("displayName", customInsertName);
            graph.lanes[1]->slots[0]->sessionRecord = juce::var(name);
            residentInput = juce::Uuid().toString();
            graph.lanes[0]->name = "SEND SOURCE"; graph.lanes[1]->name = "SEND TARGET";
            graph.lanes[0]->gainDb = -6; graph.lanes[1]->gainDb = -12;
            const bool trimSet = graph.setNodeGainDb(0,0,-9);
            expected.clear();
            pair("INPUT",sourceChannel); pair(sourceChannel,sendMachine);
            pair("INPUT",residentInput); pair(sendMachine,residentInput,1);
            pair(residentInput,targetInsert); pair(targetInsert,destinationChannel); pair(destinationChannel,"OUTPUT");
            auto presentation = graph.presentation();
            auto* role = new juce::DynamicObject(); role->setProperty("type","trimSend");
            role->setProperty("source",sourceChannel); role->setProperty("destination",destinationChannel);
            auto* sends = new juce::DynamicObject(); sends->setProperty(juce::Identifier(sendMachine),juce::var(role));
            presentation.getDynamicObject()->setProperty("sends",juce::var(sends));
            check(label + ": real source fader Trim send input SUM shared insert and target fader accepted",trimSet
                && graph.setMixerInputRouting(1,residentInput,expected,presentation).isEmpty());
        }
        else
        {
            graph.lanes[0]->outputConnected = false;
            expected = graph.routingConnections();
        }
        juce::String sourceError; const auto document = graph.session(&sourceError);
        const auto source = output.getChildFile("source.aura"), saved = output.getChildFile("worker-session.aura");
        const bool written = sourceError.isEmpty() && document.isObject() && source.replaceWithText(juce::JSON::toString(document));
        check(label + ": controlled source session written", written);
        transport::WorkerProcess worker; WorkerControlClient client;
        const bool ready = written && worker.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer())
            && await([&] { return worker.poll().phase == transport::WorkerProcess::Phase::ready; });
        check(label + ": actual child prepared without hardware streams", ready);
        struct WindowObservation { DWORD pid; bool visible = false; } windows{worker.snapshot().processId};
        if (ready) EnumWindows([](HWND window, LPARAM context) -> BOOL
        {
            auto& observation = *reinterpret_cast<WindowObservation*>(context); DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            observation.visible |= pid == observation.pid && IsWindowVisible(window);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&windows));
        visibleWorkerWindowObserved |= windows.visible;
        check(label + ": no visible child window observed after preparation", ready && !windows.visible);
        HANDLE process = ready ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, worker.snapshot().processId) : nullptr;
        bool member = false;
        const auto created = process ? nativeProcessCreation(process) : 0;
        const bool owned = process && !worker.queryJobMembership(process, member) && member && created;
        check(label + ": exact child identity and owned job verified", owned);
        const bool attached = owned && client.attachVerified(worker.mappingName() + L"-Control", GetCurrentProcessId(), worker.snapshot().processId, process)
            && await([&] { client.poll(); return client.current(); });
        check(label + ": actual acknowledged controller attached", attached);
        topology::Snapshot wiring; juce::String readError;
        const auto file = topology::preparedTopologyFile(output);
        const bool published = owned && topology::readPreparedTopology(file, worker.snapshot().processId, created, wiring, readError);
        check(label + ": production worker topology publication accepted", published);
        if (resident)
        {
            const auto displayName = [&](const juce::String& id)
            {
                for (const auto& endpoint : wiring.endpoints)
                    if (endpoint.id == id) return endpoint.displayName;
                return juce::String();
            };
            check(label + ": prepared cabinet uses the effect library name and keeps custom names",
                published && displayName(sendMachine) == listeningEffectName("Trim")
                && displayName(targetInsert) == customInsertName);
            check(label + ": display labels leave both native control identities unchanged", attached
                && juce::String::fromUTF8(client.snapshot().lanes[0].slots[0].name, int(control::nameBytes))
                    == graph.lanes[0]->slots[0]->processor->getName()
                && juce::String::fromUTF8(client.snapshot().lanes[1].slots[0].name, int(control::nameBytes))
                    == graph.lanes[1]->slots[0]->processor->getName());
        }
        bool same = published && wiring.explicitRouting == (manual || resident) && wiring.connections.size() == expected.size();
        for (const auto& route : expected)
        {
            bool found = false;
            for (const auto& edge : wiring.connections)
                found |= edge.source == route.source && edge.sourceChannel == route.sourceChannel
                    && edge.destination == route.destination && edge.destinationChannel == route.destinationChannel && edge.inputPort == route.inputPort;
            same &= found;
        }
        check(label + ": exported edges preserve exact channels ports and disconnections", same);
        if (resident)
        {
            bool binding = false, pureSum = false, sourceFader = false, actualSend = false, actualInsert = false;
            for (const auto& endpoint : wiring.endpoints)
            {
                if (endpoint.id == destinationChannel) binding = endpoint.kind == PatchGraph::Kind::mixer
                    && endpoint.lane == 1 && endpoint.slot == -1 && endpoint.inputEndpoint == residentInput;
                if (endpoint.id == residentInput) pureSum = endpoint.kind == PatchGraph::Kind::mixer
                    && endpoint.lane == -2 && endpoint.slot == -1 && endpoint.inputPorts == 8 && endpoint.inputEndpoint.isEmpty();
                if (endpoint.id == sourceChannel) sourceFader = endpoint.kind == PatchGraph::Kind::mixer
                    && endpoint.lane == 0 && endpoint.slot == -1 && endpoint.inputEndpoint.isEmpty();
                if (endpoint.id == sendMachine) actualSend = endpoint.kind == PatchGraph::Kind::processor && endpoint.lane == 0 && endpoint.slot == 0;
                if (endpoint.id == targetInsert) actualInsert = endpoint.kind == PatchGraph::Kind::processor && endpoint.lane == 1 && endpoint.slot == 0;
            }
            const auto role = wiring.presentation["sends"][juce::Identifier(sendMachine)];
            check(label + ": immutable worker publication preserves owned input SUM and unchanged fader send insert identities",published
                && wiring.endpoints.size() == 8 && binding && pureSum && sourceFader && actualSend && actualInsert);
            check(label + ": published SEND role agrees with actual source and bound destination edges",same
                && role["type"].toString() == "trimSend" && role["source"].toString() == sourceChannel
                && role["destination"].toString() == destinationChannel);
        }
        topology::Snapshot rejected;
        check(label + ": wrong PID and creation time rejected", published
            && !topology::readPreparedTopology(file, worker.snapshot().processId + 1, created, rejected, readError)
            && !topology::readPreparedTopology(file, worker.snapshot().processId, created + 1, rejected, readError));
        if (attached && published)
        {
            WorkerMixer cabinet([](control::Command) { return false; });
            cabinet.update(client.snapshot(), true, 0, {}); cabinet.setTopology(wiring);
            for (const auto size : {juce::Point<int>(980, 540), juce::Point<int>(1040, 720)})
            {
                cabinet.setSize(size.x, size.y);
                check(label + ": actual topology offscreen render " + juce::String(size.x),
                    cabinet.getPeer() == nullptr && cabinet.screenshot(output.getChildFile("cabinet-" + juce::String(size.x) + ".png")).isEmpty());
            }
            if (resident) for (const bool mixer : {false, true})
            {
                cabinet.setMixerView(mixer); cabinet.setSize(1040,720);
                const auto mode = mixer ? juce::String("mixer") : juce::String("node");
                check(label + ": actual resident SUM graph " + mode + " render remains offscreen",cabinet.getPeer() == nullptr
                    && cabinet.screenshot(output.getChildFile("cabinet-" + mode + "-1040.png")).isEmpty());
            }
            cabinet.update(client.snapshot(), false, 0, juce::String::fromUTF8("真实工作进程接线快照 · 当前控制状态未确认"));
            check(label + ": stale topology render remains offscreen", cabinet.screenshot(output.getChildFile("cabinet-stale.png")).isEmpty());
        }
        const bool stopped = worker.stop(3000); client.close();
        check(label + ": owned child exits normally without forced cleanup", stopped && worker.snapshot().cleanupComplete
            && !worker.snapshot().forced && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 0);
        if (resident)
        {
            // The child writes this stopped-state snapshot itself. This checks
            // publication/restoration, not the analytic PCM claim in EngineTests.
            const auto workerDocument = saved.existsAsFile() ? juce::JSON::parse(saved.loadFileAsString()) : juce::var();
            auto reopened = std::make_unique<ProcessGraph>();
            const auto error = workerDocument.isObject() ? reopened->loadSession(workerDocument,library) : juce::String("No worker snapshot.");
            const auto* features = workerDocument["requiredFeatures"].getArray();
            check(label + ": actual stopped worker session preserves binding required feature SEND role and exact graph on reopen",stopped
                && error.isEmpty() && reopened->lanes.size() == 2 && reopened->routingConnections() == expected
                && reopened->lanes[1]->sessionRecord["mixerInputId"].toString() == residentInput
                && workerDocument["lanes"][1]["mixerInputId"].toString() == residentInput
                && workerDocument["lanes"][1]["instanceId"].toString() == destinationChannel
                && workerDocument["cabinetPresentation"]["sends"][juce::Identifier(sendMachine)]["destination"].toString() == destinationChannel
                && features && features->contains(juce::var("mixer-input-v1")));
        }
        if (process) CloseHandle(process);
    }
    auto* result = new juce::DynamicObject(); result->setProperty("cases", checks); result->setProperty("failures", failures);
    result->setProperty("hardwareStreamsStarted", false); result->setProperty("desktopWindowRequested", false);
    result->setProperty("visibleWorkerWindowObserved", visibleWorkerWindowObserved);
    result->setProperty("scope", "Three production child-worker prepared topology publications and actual exported graph rendering, including resident input SUM SEND binding and stopped worker session restoration; this probe does not establish PCM correctness, physical audio, live repatch handoff or user gestures.");
    return juce::var(result);
}
}
