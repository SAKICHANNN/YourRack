#include "transport/DspWorker.h"
#include "transport/WorkerControlClient.h"
#include "transport/WorkerProcess.h"
#include "audio/EqTextImport.h"
#include "audio/ParametricEqProcessor.h"
#include <atomic>
#include <cmath>
#include <complex>
#include <limits>
#include <thread>

namespace aura
{
namespace
{
struct Report
{
    juce::Array<juce::var> cases; int failures = 0;
    void check(const juce::String& name, bool good)
    { auto* c = new juce::DynamicObject(); c->setProperty("name", name); c->setProperty("passed", good); cases.add(juce::var(c)); failures += !good; }
};
template<class Test> bool await(Test predicate, DWORD budget = 3000)
{
    const auto end = GetTickCount64() + budget;
    while (!predicate()) { if (GetTickCount64() >= end) return false; Sleep(1); }
    return true;
}
bool samplesNear(float actual, float expected) { return std::isfinite(actual) && std::abs(actual - expected) <= 2e-6f; }
// Real shared audio rings, finite synthetic packets, independent test producer.
// No endpoint is opened. This thread stops before its owning mapping is freed.
class Pump
{
public:
    explicit Pump(transport::Shared* mapping, uint64_t first = 1) : shared(mapping), next(first), thread([this]
    {
        while (!stop.load())
        {
            transport::Packet input{}, output{}; input.sequence = next++; input.count = transport::frames;
            for (auto& c : input.audio) c.fill(.2f);
            if (!transport::push(shared->input, input)) { valid = false; break; }
            const auto until = GetTickCount64() + 1000;
            while (!transport::pop(shared->output, output) && GetTickCount64() < until) Sleep(1);
            if (output.sequence != input.sequence || output.count != input.count) { valid = false; break; }
            last.store(output.audio[0][255]); ++blocks; Sleep(2);
        }
    }) {}
    ~Pump() { join(); }
    void join() { stop = true; if (thread.joinable()) thread.join(); }
    std::atomic<uint64_t> blocks{0}; std::atomic<float> last{0}; std::atomic<bool> valid{true};
private:
    transport::Shared* shared; uint64_t next; std::atomic<bool> stop{false}; std::thread thread;
};
bool nextPacket(transport::Shared* mapping, uint64_t seq)
{
    transport::Packet in{}, out{}; in.sequence = seq; in.count = transport::frames;
    for (auto& c : in.audio) c.fill(.2f);
    return transport::push(mapping->input, in) && await([&] { return transport::pop(mapping->output, out); }) && out.sequence == seq;
}
}
struct LiveSessionTests
{
    static void shelfSave(Report& r, const juce::File& dir, bool shorter)
    {
        const auto label = juce::String(shorter ? "short linear shelf" : "linear shelf");
        PluginLibrary library;
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        auto slot = library.builtin(shorter ? "low-q-shelf-linear-short" : "low-q-shelf-linear");
        auto* original = slot ? dynamic_cast<QShelfProcessor*>(slot->processor.get()) : nullptr;
        if (!original || !original->setParameterPlain("frequencyHz", 1000)
            || !original->setParameterPlain("gainDb", 9) || !original->setParameterPlain("shelfQ", .707f))
        { r.check(label + ": create shelf", false); return; }
        graph->lanes[0]->slots.push_back(std::move(slot));
        juce::String error;
        const auto document = graph->session(&error);
        const auto input = dir.getChildFile("input.aura"), stopped = dir.getChildFile("stopped.aura");
        const auto text = juce::JSON::toString(document);
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraShelfLiveSave");
        transport::Mapping mapping; DspWorker worker; WorkerControlClient client;
        const bool setup = error.isEmpty() && document.isObject() && input.replaceWithText(text)
            && mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), input, stopped, false).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; })
            && client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        auto* effect = setup ? dynamic_cast<QShelfProcessor*>(worker.engine.lanes[0]->slots[0]->processor.get()) : nullptr;
        r.check(label + ": prepared worker and verified client", effect && effect->isPrepared());
        if (!effect) return;

        // 1500 Hz puts exactly eight cycles in one 256-frame packet. Phase
        // and integer latency therefore do not affect the RMS comparison.
        constexpr double angle = 2.0 * std::numbers::pi / 32.0;
        const auto expected = [&](QShelfSettings settings)
        {
            const auto c = QShelfKernel::coefficients(settings, 48000);
            const auto z = std::polar(1.0, -angle);
            return .125 / std::sqrt(2.0) * std::abs((c.b0 + c.b1 * z + c.b2 * z * z) / (1.0 + c.a1 * z + c.a2 * z * z));
        };
        uint64_t sequence = 1;
        double outputRms = 0;
        const auto packet = [&]
        {
            transport::Packet in{}, out{}; in.sequence = sequence++; in.count = transport::frames;
            for (size_t n = 0; n < transport::frames; ++n) in.audio[0][n] = float(.125 * std::sin(angle * n));
            if (!transport::push(mapping.data->input, in) || !await([&] { return transport::pop(mapping.data->output, out); })
                || out.sequence != in.sequence || out.count != in.count) return false;
            double sum = 0;
            for (size_t n = 0; n < transport::frames; ++n)
            {
                if (!std::isfinite(out.audio[0][n]) || !samplesNear(out.audio[1][n], 0)) return false;
                sum += double(out.audio[0][n]) * out.audio[0][n];
            }
            outputRms = std::sqrt(sum / transport::frames);
            return true;
        };
        const auto latency = worker.engine.pdcLatency;
        bool packets = true;
        for (size_t n = 0; n < effect->preparedInputHistorySamples() / transport::frames + 3; ++n) packets = packet() && packets;
        const auto oldRms = expected(effect->settings());
        r.check(label + ": original Q is heard before editing", packets && std::abs(outputRms - oldRms) < 2e-4);

        const bool changed = effect->setParameterPlain("shelfQ", 1.8f);
        const auto target = effect->settings();
        const auto newRms = expected(target);
        const bool queued = client.requestSave(); worker.serviceMainThread(); client.poll();
        const auto ticket = client.saveResult().sequence;
        const auto file = liveSessionFile(dir, ticket);
        const bool early = packet(); worker.serviceMainThread(); client.poll();
        r.check(label + ": immediate save waits during old-FIR output", changed && queued && early
            && client.savePending() && file.getSize() == 0 && worker.requestedSave.load() == 0
            && std::abs(outputRms - oldRms) < 2e-4 && std::abs(newRms - oldRms) > .001);

        const auto until = GetTickCount64() + 3000;
        while (client.savePending() && worker.requestedSave.load() != ticket && GetTickCount64() < until)
        { packets = packet() && packets; worker.serviceMainThread(); client.poll(); }
        const bool fenced = effect->linearRequestedIsAudible() && client.savePending()
            && worker.requestedSave.load() == ticket && worker.completedSave.load() != ticket && file.getSize() == 0;
        packets = packet() && packets; worker.serviceMainThread(); client.poll();
        ProcessGraph reopened;
        const auto receipt = client.saveResult();
        const bool saved = receipt.phase == WorkerControlClient::SavePhase::succeeded
            && readLiveSessionReceipt(file, ticket, receipt.workerPid, receipt.workerCreated)
            && reopened.loadSession(juce::JSON::parse(file), library).isEmpty();
        auto* restored = saved ? dynamic_cast<QShelfProcessor*>(reopened.lanes[0]->slots[0]->processor.get()) : nullptr;
        r.check(label + ": new audible Q and saved Q agree after the fresh output fence", packets && fenced
            && restored && restored->isLinear() && restored->settings() == target && input.loadFileAsString() == text
            && restored->getName() == effect->getName() && worker.engine.pdcLatency == latency
            && std::abs(outputRms - newRms) < 2e-4);
        InterlockedExchange(&mapping.data->stop, 1);
        r.check(label + ": worker stops naturally", await([&] { return worker.serviceMainThread(); }) && worker.exitCode() == 0);
    }
    // Actual system worker/control/rings, without opening an audio endpoint.
    // Save immediately after tuning, before any candidate can reach audio.
    static void parametricSave(Report& r, const juce::File& dir, bool master, int scenario, bool minimum = false)
    {
        using Eq = ParametricEqProcessor;
        const auto label = juce::String(minimum ? "minimum PEQ" : master ? "master linear PEQ" : "branch linear PEQ")
            + " / " + juce::String(scenario);
        PluginLibrary library; auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        (master ? graph->master : *graph->lanes[0]).slots.push_back(library.builtin(minimum ? "parametric-eq" : "parametric-eq-linear"));
        juce::String error; const auto document = graph->session(&error);
        const auto input = dir.getChildFile("input.aura"), stopped = dir.getChildFile("stopped.aura");
        transport::Mapping mapping; DspWorker worker;
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraParametricLiveSave");
        bool setup = error.isEmpty() && document.isObject() && input.replaceWithText(juce::JSON::toString(document))
            && mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), input, stopped, false).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        WorkerControlClient client;
        setup = setup && client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        auto* effect = setup ? dynamic_cast<Eq*>((master ? worker.engine.master : *worker.engine.lanes[0]).slots[0]->processor.get()) : nullptr;
        r.check(label + ": actual prepared worker and verified control client", effect && effect->isPrepared());
        if (!effect) return;
        const auto original = input.loadFileAsString(); const auto latency = worker.engine.pdcLatency;
        const auto heard = effect->settings(); const auto heardImpulse = effect->linearPreparedImpulse();
        Eq requested; requested.setParameterPlain("preamp", -6);
        if (scenario == 1)
        {
            requested.setParameterPlain("band3Hz", 20); requested.setParameterPlain("band3Gain", 12); requested.setParameterPlain("band3Q", 8);
        }
        juce::MemoryBlock targetState; requested.getStateInformation(targetState);
        effect->setStateInformation(targetState.getData(), int(targetState.getSize()));
        const auto target = effect->settings(); const auto started = GetTickCount64();
        const bool queued = client.requestSave(); worker.serviceMainThread(); client.poll();
        const auto ticket = client.saveResult().sequence; const auto file = liveSessionFile(dir, ticket);
        r.check(label + ": SAVE freezes at exact requested tuning before early audio", queued && effect->stateWasAccepted()
            && client.savePending() && file.getSize() == 0
            && (minimum ? worker.requestedSave.load() == ticket : worker.requestedSave.load() == 0));
        if (scenario == 3)
        {
            InterlockedExchange(&mapping.data->stop, 1);
            const bool finished = await([&] { return worker.serviceMainThread(); });
            const auto saved = juce::JSON::parse(stopped); auto reopened = std::make_unique<ProcessGraph>();
            const bool loaded = saved.isObject() && reopened->loadSession(saved, library).isEmpty() && reopened->prepare(48000, 256).isEmpty();
            auto* restored = loaded ? dynamic_cast<Eq*>((master ? reopened->master : *reopened->lanes[0]).slots[0]->processor.get()) : nullptr;
            r.check(label + ": Stop clears pending-save pointers before release and preserves requested draft", finished
                && worker.exitCode() == 0 && worker.requestedSave.load() == 0 && file.getSize() == 0 && !effect->isPrepared()
                && effect->linearEditCancelledOnRelease() && restored && restored->settings() == target
                && restored->phaseMode() == Eq::PhaseMode::linearPhase && input.loadFileAsString() == original);
            reopened->release(); client.close(); return;
        }
        uint64_t sequence = 1;
        const bool early = nextPacket(mapping.data, sequence++); worker.serviceMainThread(); client.poll();
        if (minimum)
        {
            r.check(label + ": unchanged minimum mode saves on its first existing output fence", early
                && client.saveResult().phase == WorkerControlClient::SavePhase::succeeded
                && readLiveSessionReceipt(file, ticket, client.saveResult().workerPid, client.saveResult().workerCreated));
        }
        else
        {
            r.check(label + ": one early old-FIR block cannot complete the save", early
                && (client.savePending() || (scenario == 1 && client.saveResult().phase == WorkerControlClient::SavePhase::failed
                    && client.saveResult().error == ERROR_INVALID_DATA))
                && worker.completedSave.load() != ticket && file.getSize() == 0);
            if (scenario == 2)
            {
                const bool expired = await([&] { worker.serviceMainThread(); client.poll(); return !client.savePending(); });
                r.check(label + ": no-input retains original absolute timeout and unfreezes control", expired && GetTickCount64() - started >= 1000
                    && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_TIMEOUT
                    && file.getSize() == 0 && worker.isThreadRunning() && worker.controls->saving == 0 && worker.requestedSave.load() == 0);
            }
            else
            {
                bool packets = true;
                const auto limit = GetTickCount64() + 3000;
                // Stop feeding at the newly published fence, independently of
                // when the background owner ACK becomes visible to this thread.
                while ((scenario == 1 ? effect->linearEditPending() || client.savePending()
                                      : client.savePending() && worker.requestedSave.load() != ticket)
                       && GetTickCount64() < limit)
                { packets &= nextPacket(mapping.data, sequence++); worker.serviceMainThread(); client.poll(); Sleep(1); }
                worker.serviceMainThread(); client.poll();
                if (scenario == 1)
                {
                    r.check(label + ": quality refusal preserves heard FIR and publishes no live state", packets
                        && !effect->linearEditPending() && !effect->linearRequestedIsAudible() && effect->linearError().contains("0.10 dB")
                        && effect->linearAudibleSettings() == heard && effect->linearPreparedImpulse() == heardImpulse
                        && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_INVALID_DATA
                        && file.getSize() == 0 && worker.controls->saving == 0);
                    const bool retry = client.requestSave(); worker.serviceMainThread(); client.poll();
                    const auto rejectedTicket = client.saveResult().sequence;
                    nextPacket(mapping.data, sequence++); worker.serviceMainThread(); client.poll();
                    r.check(label + ": repeated save cannot disguise still-unapplied PEQ target", retry
                        && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_INVALID_DATA
                        && liveSessionFile(dir, rejectedTicket).getSize() == 0);
                }
                else
                {
                    r.check(label + ": adopted target requires a later fresh output before state capture", packets
                        && effect->linearRequestedIsAudible() && effect->linearAudibleSettings() == target && client.savePending()
                        && worker.requestedSave.load() == ticket && worker.completedSave.load() != ticket && file.getSize() == 0);
                    const bool output = nextPacket(mapping.data, sequence++); worker.serviceMainThread(); client.poll();
                    r.check(label + ": live save closes applied requested state and keeps PDC", output
                        && client.saveResult().phase == WorkerControlClient::SavePhase::succeeded && worker.engine.pdcLatency == latency
                        && readLiveSessionReceipt(file, ticket, client.saveResult().workerPid, client.saveResult().workerCreated));
                    auto reopened = std::make_unique<ProcessGraph>();
                    const bool loaded = reopened->loadSession(juce::JSON::parse(file), library).isEmpty() && reopened->prepare(48000, 256).isEmpty();
                    auto* restored = loaded ? dynamic_cast<Eq*>((master ? reopened->master : *reopened->lanes[0]).slots[0]->processor.get()) : nullptr;
                    juce::AudioBuffer<float> in(2, 256), out(2, 256);
                    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 256; ++n) in.setSample(ch, n, ch ? -.1f : .2f);
                    if (restored) for (size_t n = 0; n < restored->preparedInputHistorySamples() / 256 + 4; ++n)
                        reopened->process(in.getArrayOfReadPointers(), 2, out.getArrayOfWritePointers(), 2, 256);
                    bool pcm = restored != nullptr;
                    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 256; ++n)
                        pcm &= samplesNear(out.getSample(ch, n), float((ch ? -.1 : .2) * std::pow(10., -6. / 20.)));
                    r.check(label + ": reopened machine restores exact requested settings phase and stereo PCM", restored
                        && restored->settings() == target && restored->phaseMode() == Eq::PhaseMode::linearPhase && pcm);
                    reopened->release();
                }
            }
        }
        InterlockedExchange(&mapping.data->stop, 1);
        r.check(label + ": healthy cooperative stop releases save owners and preserves original input", await([&] { return worker.serviceMainThread(); })
            && worker.exitCode() == 0 && worker.requestedSave.load() == 0 && input.loadFileAsString() == original);
        client.close();
    }
    static void curveStop(Report& r,const juce::File& dir,bool master)
    {
        const auto label=juce::String(master?"master curve stop":"branch curve stop");
        juce::String error;
        auto document=makeEqTextSession("GraphicEQ: 20 0; 20000 0\n","Stop pending curve",error, master ? GraphicEqDesign::PhaseMode::linearPhase : GraphicEqDesign::PhaseMode::minimumPhase);
        if(master && document.isObject())
        {
            document["master"].getDynamicObject()->setProperty("slots",document["lanes"][0]["slots"]);
            document["lanes"][0].getDynamicObject()->setProperty("slots",juce::var(juce::Array<juce::var>{}));
        }
        const auto input=dir.getChildFile("input.aura"),stopped=dir.getChildFile("stopped.aura");
        transport::Mapping mapping;DspWorker worker;
        const auto name=transport::WorkerProcess::uniqueLocalName(L"AuraPendingCurveStop");
        const bool setup=document.isObject() && error.isEmpty() && input.replaceWithText(juce::JSON::toString(document))
            && mapping.open(name,true) && worker.initialise(juce::String(name.c_str()),input,stopped,false).isEmpty()
            && await([&]{return transport::acquire(mapping.data->ready)==1;});
        auto* lane=setup?(master?&worker.engine.master:worker.engine.lanes[0].get()):nullptr;
        auto* effect=lane?dynamic_cast<GraphicEqProcessor*>(lane->slots[0]->processor.get()):nullptr;
        r.check(label+": real prepared worker starts without any audio input",effect && effect->isPrepared());
        if(!effect)return;
        const auto flat=effect->curve();std::string problem;
        auto* provenance=new juce::DynamicObject;provenance->setProperty("retainedExtension",17);
        lane->slots[0]->sessionRecord.getDynamicObject()->setProperty("curveEdit",juce::var(provenance));
        const bool requested=effect->requestLiveCurve(GraphicEqCurve{{{20,-6},{20000,-6}},0},problem)
            && effect->requestLiveCurve(GraphicEqCurve{{{20,-9},{20000,-9}},0},problem);
        InterlockedExchange(&mapping.data->stop,1);
        const bool finished=await([&]{return worker.serviceMainThread();});
        const auto saved=juce::JSON::parse(stopped);
        const auto slot=master?saved["master"]["slots"][0]:saved["lanes"][0]["slots"][0];
        r.check(label+": immediate Stop preserves fully applied curve and labels the cancelled instance",requested && finished
            && worker.exitCode()==0 && effect->curve()==flat && !effect->hasLiveCurveEdits()
            && slot["curveEdit"]["unadoptedOnStop"].isBool() && bool(slot["curveEdit"]["unadoptedOnStop"])
            && int(slot["curveEdit"]["retainedExtension"])==17);
        effect->releaseResources();const auto repeated=worker.engine.workerSession(&error);
        const auto again=master?repeated["master"]["slots"][0]:repeated["lanes"][0]["slots"][0];
        r.check(label+": repeated release does not erase the cancellation outcome",error.isEmpty()
            && bool(again["curveEdit"]["unadoptedOnStop"]));
        PluginLibrary library;auto fresh=std::make_unique<ProcessGraph>();
        const bool restored=fresh->loadSession(saved,library).isEmpty() && fresh->prepare(48000,256).isEmpty();
        fresh->release();const auto next=fresh->session(&error);
        const auto nextSlot=master?next["master"]["slots"][0]:next["lanes"][0]["slots"][0];
        r.check(label+": new lifetime clears stale cancellation while retaining provenance",restored && error.isEmpty()
            && !nextSlot["curveEdit"].hasProperty("unadoptedOnStop") && int(nextSlot["curveEdit"]["retainedExtension"])==17);
    }
    static void curveSave(Report& r, const juce::File& dir, bool master, bool refuse, bool timeout)
    {
        const auto label = juce::String(master ? "master linear" : refuse ? "refused" : timeout ? "no-input" : "branch minimum");
        juce::String error;
        auto document = makeEqTextSession("GraphicEQ: 20 0; 20000 0\n", "Pending curve save", error, master ? GraphicEqDesign::PhaseMode::linearPhase : GraphicEqDesign::PhaseMode::minimumPhase);
        if (document.isObject())
        {
            document.getDynamicObject()->setProperty("protection", false);
            if (master)
            {
                document["master"].getDynamicObject()->setProperty("slots", document["lanes"][0]["slots"]);
                document["lanes"][0].getDynamicObject()->setProperty("slots", juce::var(juce::Array<juce::var>{}));
            }
        }
        const auto input=dir.getChildFile("input.aura");
        transport::Mapping mapping; DspWorker worker;
        const auto name=transport::WorkerProcess::uniqueLocalName(L"AuraCurveSave");
        bool setup=error.isEmpty() && document.isObject() && input.replaceWithText(juce::JSON::toString(document))
            && mapping.open(name,true) && worker.initialise(juce::String(name.c_str()),input,dir.getChildFile("stopped.aura"),false).isEmpty()
            && await([&]{return transport::acquire(mapping.data->ready)==1;});
        WorkerControlClient client;
        setup=setup && client.attachVerified(name+L"-Control",GetCurrentProcessId(),GetCurrentProcessId(),GetCurrentProcess())
            && await([&]{worker.serviceMainThread();client.poll();return client.current();});
        auto* effect=setup?dynamic_cast<GraphicEqProcessor*>((master?worker.engine.master: *worker.engine.lanes[0]).slots[0]->processor.get()):nullptr;
        r.check(label+": actual prepared curve worker and verified control client",effect && effect->isPrepared());
        if (!effect) return;
        const auto flat=effect->curve(); const auto latency=worker.engine.pdcLatency;
        const GraphicEqCurve wanted=refuse?GraphicEqCurve{{{20,0},{999,0},{1000,-60},{1001,0},{20000,0}},0}
                                         :GraphicEqCurve{{{20,-6},{20000,-6}},0};
        std::string problem;
        const auto saveStarted=GetTickCount64();
        const bool requested=effect->requestLiveCurve(wanted,problem) && client.requestSave();
        worker.serviceMainThread();client.poll();
        const auto ticket=client.saveResult().sequence;const auto file=liveSessionFile(dir,ticket);
        r.check(label+": save freezes before pending curve can be captured",requested && effect->liveCurveEditPending()
            && client.savePending() && worker.requestedSave.load()==0 && file.getSize()==0);
        uint64_t sequence=1;
        const bool first=nextPacket(mapping.data,sequence++);worker.serviceMainThread();client.poll();
        r.check(label+": one early output cannot acknowledge an unheard curve",first && client.savePending()
            && worker.completedSave.load()!=ticket && file.getSize()==0);
        if (timeout)
        {
            const bool expired=await([&]{worker.serviceMainThread();client.poll();return !client.savePending();});
            r.check(label+": pending curve retains the original absolute save timeout",expired
                && GetTickCount64()-saveStarted>=1000 && client.saveResult().phase==WorkerControlClient::SavePhase::failed
                && client.saveResult().error==ERROR_TIMEOUT && file.getSize()==0 && worker.isThreadRunning());
        }
        else
        {
            const auto deadline=GetTickCount64()+3000;
            bool packets=true;
            while (effect->liveCurveEditPending() && GetTickCount64()<deadline)
            {
                packets &= nextPacket(mapping.data,sequence++);
                worker.serviceMainThread();client.poll();Sleep(1);
            }
            if (refuse)
            {
                r.check(label+": design refusal fails save without publishing the old curve as requested",packets
                    && !effect->liveCurveEditPending() && effect->curve()==flat && !effect->liveCurveError().empty()
                    && client.saveResult().phase==WorkerControlClient::SavePhase::failed
                    && client.saveResult().error==ERROR_INVALID_DATA && file.getSize()==0);
                const bool retry=client.requestSave();worker.serviceMainThread();
                const auto retryTicket=client.saveResult().sequence;
                const bool output=nextPacket(mapping.data,sequence++);worker.serviceMainThread();client.poll();
                r.check(label+": explicit later save can retain the still-audible curve",retry && output
                    && client.saveResult().phase==WorkerControlClient::SavePhase::succeeded
                    && readLiveSessionReceipt(liveSessionFile(dir,retryTicket),retryTicket,client.saveResult().workerPid,client.saveResult().workerCreated));
            }
            else
            {
                r.check(label+": adoption publishes a fresh output fence after the curve settles",packets
                    && !effect->liveCurveEditPending() && effect->curve()==wanted && client.savePending()
                    && worker.requestedSave.load()==ticket && worker.completedSave.load()!=ticket && file.getSize()==0);
                const bool output=nextPacket(mapping.data,sequence++);worker.serviceMainThread();client.poll();
                r.check(label+": live save acknowledges only the adopted state and closed receipt",output
                    && client.saveResult().phase==WorkerControlClient::SavePhase::succeeded && worker.engine.pdcLatency==latency
                    && readLiveSessionReceipt(file,ticket,client.saveResult().workerPid,client.saveResult().workerCreated));
                PluginLibrary library;auto reopened=std::make_unique<ProcessGraph>();
                const bool loaded=reopened->loadSession(juce::JSON::parse(file),library).isEmpty()
                    && reopened->prepare(48000,256).isEmpty();
                auto* restored=loaded?dynamic_cast<GraphicEqProcessor*>((master?reopened->master:*reopened->lanes[0]).slots[0]->processor.get()):nullptr;
                juce::AudioBuffer<float> in(2,256),out(2,256);
                for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)in.setSample(ch,n,.2f);
                if(restored)for(size_t i=0;i<(restored->requiredHistorySamples()+size_t(latency)+255)/256+4;++i)
                    reopened->process(in.getArrayOfReadPointers(),2,out.getArrayOfWritePointers(),2,256);
                bool pcm=restored!=nullptr;
                for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)
                    pcm &= restored && samplesNear(out.getSample(ch,n),float(.2*std::pow(10.,-6./20.)));
                r.check(label+": reopened save restores the requested curve and real stereo PCM",restored
                    && restored->curve()==wanted && restored->phaseMode()==effect->phaseMode()
                    && reopened->pdcLatency==latency && pcm);
                reopened->release();
            }
        }
        InterlockedExchange(&mapping.data->stop,1);
        r.check(label+": cooperative shutdown releases the pending-save owner",await([&]{return worker.serviceMainThread();})
            && worker.exitCode()==0 && worker.requestedSave.load()==0);
        client.close();
    }
    static void processingBudget(Report& r, const juce::File& input, const juce::File& dir)
    {
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraProcessingTime");
        DspWorker worker; PluginLibrary library; ProcessGraph reference;
        const bool setup = mapping.open(name, true)
            && worker.initialise(juce::String(name.c_str()), input, dir.getChildFile("timed-stop.aura"), false).isEmpty()
            && reference.loadSession(juce::JSON::parse(input), library).isEmpty() && reference.prepare(48000, 256).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        WorkerControlClient client;
        const bool attached = setup && client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        r.check("processing meter uses actual worker and existing verified control channel", attached);
        if (!attached) return;
        r.check("ready worker without DSP input reports unavailable processing time", client.snapshot().processingTime.blocks == 0);
        // A newly received reply may describe an old completion. Supply a
        // known stale timestamp through this real, verified control ring; no
        // clock sleep or DSP work is needed to expose the receipt-age mistake.
        LARGE_INTEGER frequency{}, now{};
        const bool clock = QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0
            && QueryPerformanceCounter(&now) && now.QuadPart >= 0
            && frequency.QuadPart <= (std::numeric_limits<int64_t>::max() - now.QuadPart) / 10
            && now.QuadPart > frequency.QuadPart * 2;
        control::Reply queued{}; queued.state = worker.controls->capture();
        queued.state.processingTime = {20, 55, 1.1, 256000.0 / 48000.0, 1,
            clock ? uint64_t(now.QuadPart - frequency.QuadPart * 8 / 5) : 0};
        const bool staleQueued = control::push(worker.controls->channel.data->replies, queued); client.poll();
        r.check("newly received stale completion stays unknown while verified control remains current", clock && staleQueued
            && client.current() && client.snapshot().processingTime.blocks == 1 && client.processingTime().blocks == 0);
        queued.state = worker.controls->capture();
        queued.state.processingTime = {20, 55, 1.1, 256000.0 / 48000.0, 2,
            clock ? uint64_t(now.QuadPart + frequency.QuadPart * 10) : 0};
        const bool futureQueued = control::push(worker.controls->channel.data->replies, queued); client.poll();
        r.check("future completion timestamp cannot appear as a current processing measurement", clock && futureQueued
            && client.current() && client.snapshot().processingTime.blocks == 2 && client.processingTime().blocks == 0);
        bool exact = true;
        for (uint64_t sequence = 1; sequence <= 4; ++sequence)
        {
            transport::Packet in{}, out{}; in.sequence = sequence; in.count = transport::frames;
            std::array<std::array<float, transport::frames>, 2> expected{};
            for (unsigned c = 0; c < 2; ++c) for (unsigned n = 0; n < transport::frames; ++n)
                in.audio[c][n] = float(int((n * 3 + sequence + c) % 17) - 8) / 64.0f;
            const float* source[]{in.audio[0].data(), in.audio[1].data()};
            float* destination[]{expected[0].data(), expected[1].data()};
            reference.process(source, 2, destination, 2, transport::frames);
            const bool output = transport::push(mapping.data->input, in)
                && await([&] { return transport::pop(mapping.data->output, out); });
            exact &= output && out.sequence == sequence && out.count == transport::frames && out.flags == 0;
            for (unsigned c = 0; c < 2; ++c) for (unsigned n = 0; n < transport::frames; ++n)
                exact &= std::bit_cast<uint32_t>(out.audio[c][n]) == std::bit_cast<uint32_t>(expected[c][n]);
        }
        r.check("metered worker preserves every synthetic PCM sample against separately prepared graph", exact
            && mapping.data->latencySamples == uint32_t(reference.pdcLatency));
        const bool measured = await([&]
        { worker.serviceMainThread(); client.poll(); return client.current() && client.snapshot().processingTime.blocks == 4; });
        const auto time = client.snapshot().processingTime;
        r.check("real completed worker blocks publish finite processing time with base-rate budget", measured
            && client.processingTime().blocks == 4 && time.completedQpc > 0
            && std::isfinite(time.meanPercent) && time.meanPercent >= 0 && std::isfinite(time.peakPercent)
            && time.peakPercent >= time.meanPercent && std::isfinite(time.lastMilliseconds) && time.lastMilliseconds >= 0
            && std::abs(time.blockMilliseconds - 256000.0 / 48000.0) < 1e-12);
        const bool expired = await([&]
        { worker.serviceMainThread(); client.poll(); return client.current() && client.snapshot().processingTime.blocks == 0; });
        r.check("idle DSP timing expires while control telemetry remains current", measured && expired && worker.isThreadRunning());
        const bool resumed = nextPacket(mapping.data, 5) && await([&]
        { worker.serviceMainThread(); client.poll(); return client.current() && client.snapshot().processingTime.blocks == 5; });
        r.check("new completed block restores timing without counting idle as processing", resumed
            && client.snapshot().processingTime.peakPercent >= time.peakPercent);
        InterlockedExchange(&mapping.data->stop, 1);
        r.check("metered synthetic worker stops normally without endpoint initialization", await([&] { return worker.serviceMainThread(); }) && worker.exitCode() == 0);
        client.close(); reference.release();
    }
    // Deliberately holds one real process callback to discriminate a prior
    // in-flight block from the required block started after save publication.
    class Gate final : public EffectBase
    {
    public:
        std::atomic<bool> entered{false}, release{false}; std::function<void()> save;
        const juce::String getName() const override { return "Live fence gate"; }
        void prepareToPlay(double, int) override {}
        void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override
        { entered = true; while (!release.load()) std::this_thread::yield(); }
        void getStateInformation(juce::MemoryBlock& bytes) override
        { if (save) save(); const float value = .8f; bytes.replaceAll(&value, sizeof(value)); }
        void setStateInformation(const void*, int) override {}
    };
    static void barrier(Report& r, const juce::File& input, const juce::File& dir)
    {
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraLiveFence");
        DspWorker worker;
        bool setup = mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), input, dir.getChildFile("stop.aura"), false).isEmpty();
        if (setup) { worker.signalThreadShouldExit(); setup = worker.waitForThreadToExit(3000); }
        Gate* gate = nullptr;
        if (setup)
        {
            worker.engine.release(); auto slot = std::make_unique<Slot>();
            auto fixture = std::make_unique<Gate>(); gate = fixture.get(); slot->processor = std::move(fixture);
            // This injected test provider must carry a truthful schema2 identity;
            // it is not a runtime builtin or a loadable third-party plugin.
            slot->identity = session::identity("AURA-Test", "test-fixture", "live-fence-gate");
            slot->locator = session::locator("unknown", "", "");
            slot->description.pluginFormatName = "AURA-Test"; slot->description.name = "Live fence gate";
            worker.engine.lanes[0]->slots.clear(); worker.engine.lanes[0]->slots.push_back(std::move(slot));
            setup = worker.engine.prepare(48000, 256).isEmpty() && worker.startThread()
                && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        }
        r.check("fence fixture is installed only between real DSP thread lifetimes", setup);
        if (!setup) return;
        WorkerControlClient client;
        setup = client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        transport::Packet in{}, out{}; in.sequence = 1; in.count = transport::frames;
        setup &= transport::push(mapping.data->input, in) && await([&] { return gate->entered.load(); });
        r.check("prior actual process callback is still in flight before save request", setup);
        if (!setup) { gate->release = true; return; }
        const bool requested = client.requestSave(); worker.serviceMainThread(); client.poll();
        const auto seq = client.saveResult().sequence;
        const auto file = liveSessionFile(dir, seq);
        r.check("request publishes only after current process already began", requested && worker.requestedSave.load() == seq && client.savePending());
        gate->release = true;
        r.check("prior block returns real output successfully", await([&] { return transport::pop(mapping.data->output, out); }) && out.sequence == 1);
        worker.serviceMainThread(); client.poll();
        r.check("prior block cannot complete new save ticket", client.savePending() && worker.completedSave.load() != seq && file.getSize() == 0);
        bool nestedSafe = true; int saves = 0;
        gate->save = [&]
        {
            ++saves; nestedSafe &= !worker.serviceMainThread() && worker.controls != nullptr && !worker.finalized;
            // Actual DSP must remain able to process while state callback runs.
            nestedSafe &= nextPacket(mapping.data, 3);
        };
        r.check("a new process block completes post-request ticket", nextPacket(mapping.data, 2) && worker.completedSave.load() == seq);
        worker.serviceMainThread(); client.poll();
        r.check("save capture rejects nested service and audio continues", nestedSafe && saves == 1 && worker.exitCode() == 0
            && client.saveResult().phase == WorkerControlClient::SavePhase::succeeded);
        r.check("ack proves matching sequence identity and already closed file", readLiveSessionReceipt(file, seq,
            client.saveResult().workerPid, client.saveResult().workerCreated));
        gate->save = [&] { InterlockedExchange(&mapping.data->stop, 1); nestedSafe &= !worker.serviceMainThread(); };
        const bool stopRequest = client.requestSave(); worker.serviceMainThread(); const auto stoppedTicket = client.saveResult().sequence;
        const bool stopBlock = nextPacket(mapping.data, 4); worker.serviceMainThread(); client.poll();
        r.check("stop inside actual state callback cannot publish success receipt", stopRequest && stopBlock && nestedSafe
            && client.saveResult().phase != WorkerControlClient::SavePhase::succeeded && liveSessionFile(dir, stoppedTicket).getSize() == 0);
        gate->save = {}; await([&] { return worker.serviceMainThread(); }); client.close();
        r.check("live capture keeps normal cooperative stopped snapshot path", worker.exitCode() == 0 && juce::JSON::parse(dir.getChildFile("stop.aura")).isObject());
    }
    static void bridge(Report& r)
    {
        ProcessGraph graph; WorkerControlBridge bridge(graph);
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraLiveReply"); control::Mapping client;
        auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<Gate>();
        graph.lanes[0]->slots.push_back(std::move(slot));
        const bool setup = bridge.initialise(name, GetCurrentProcessId()) && client.open(name, GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess());
        r.check("async bridge uses production control ring", setup); if (!setup) return;
        bool frozen = false; DWORD result = ERROR_IO_PENDING;
        bridge.setSaveHandler([&](uint64_t)
        {
            auto& editor = bridge.editors[0][0]; auto* peer = editor ? editor->getPeer() : nullptr;
            frozen = editor && !editor->isEnabled() && peer && !IsWindowEnabled(static_cast<HWND>(peer->getNativeHandle()));
            bridge.poll(); return ERROR_IO_PENDING;
        }, [&](uint64_t) { bridge.poll(); return result; });
        control::push(client.data->commands, control::Command{1, control::Op::editor, 0, 0, 1}); bridge.poll();
        control::Reply reply{}; while (control::pop(client.data->replies, reply)) {}
        control::push(client.data->commands, control::Command{2, control::Op::save, control::masterLane, 0, 0});
        control::push(client.data->commands, control::Command{3, control::Op::gainDb, 0, 0, -6}); bridge.poll();
        r.check("pending save freezes JUCE and native editor inputs before handler", frozen && bridge.saving == 2 && graph.lanes[0]->gainDb == 0);
        for (uint32_t i = control::acquire(client.data->replies.write) - control::acquire(client.data->replies.read); i < control::capacity; ++i)
        { control::Reply filler{}; filler.state = bridge.capture(); control::push(client.data->replies, filler); }
        result = ERROR_SUCCESS; bridge.poll(); const auto revision = bridge.revision;
        r.check("completed save retains exact ack under full reply ring", bridge.pending && !bridge.saving && graph.lanes[0]->gainDb == 0);
        bridge.nextTelemetryAt = 0; bridge.poll();
        r.check("new telemetry cannot overtake a backpressured ack", bridge.pending && bridge.revision == revision);
        while (control::pop(client.data->replies, reply)) {}
        bridge.poll(); std::vector<control::Reply> acks;
        while (control::pop(client.data->replies, reply)) if (reply.sequence) acks.push_back(reply);
        auto& editor = bridge.editors[0][0];
        r.check("save ack precedes subsequent mixer command and restores native inputs", acks.size() == 2 && acks[0].sequence == 2 && !acks[0].error
            && acks[1].sequence == 3 && acks[1].state.revision > acks[0].state.revision && graph.lanes[0]->gainDb == -6
            && editor->isEnabled() && IsWindowEnabled(static_cast<HWND>(editor->getPeer()->getNativeHandle())));
    }
    static void softFailures(Report& r, const juce::File& input, const juce::File& dir)
    {
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraLiveSoft"); DspWorker worker;
        const bool setup = mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), input, dir.getChildFile("soft-stop.aura"), false).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        WorkerControlClient client;
        const bool attached = setup && client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        r.check("no-input worker is ready with verified control endpoint", attached); if (!attached) return;
        r.check("save request can queue behind prior mixer intent", client.send({0, control::Op::gainDb, 0, 0, -3}) && client.requestSave());
        r.check("pending save rejects additional ordinary commands", !client.send({0, control::Op::mute, 0, 0, 1}) && !client.requestSave());
        const auto ticket = client.saveResult().sequence; const auto started = GetTickCount64();
        const bool expired = await([&] { worker.serviceMainThread(); client.poll(); return !client.savePending(); });
        r.check("no-input barrier expires at 1s and leaves healthy worker running", expired && GetTickCount64() - started >= 1000
            && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_TIMEOUT
            && worker.exitCode() == 0 && worker.isThreadRunning());
        r.check("failed save does not publish a readable valid session", !readLiveSessionReceipt(liveSessionFile(dir, ticket), ticket,
            client.saveResult().workerPid, client.saveResult().workerCreated));
        r.check("healthy worker accepts next save after timeout", client.requestSave()); worker.serviceMainThread();
        const auto second = client.saveResult().sequence;
        worker.completedSave.store(ticket); worker.serviceMainThread(); client.poll();
        r.check("late old completion cannot satisfy a new exact ticket", client.savePending() && worker.liveSequence == second);
        r.check("new real process output permits retry", nextPacket(mapping.data, 1)); worker.serviceMainThread(); client.poll();
        r.check("retry succeeds with prior acknowledged gain preserved", client.saveResult().phase == WorkerControlClient::SavePhase::succeeded
            && double(juce::JSON::parse(liveSessionFile(dir, second))["lanes"][0]["gainDb"]) == -3);
        const auto third = second + 1; const auto collision = liveSessionFile(dir, third); collision.replaceWithText("foreign existing file");
        r.check("collision sends another request", client.requestSave()); worker.serviceMainThread(); client.poll();
        r.check("CREATE_NEW collision is a soft failure and never overwrites", client.saveResult().phase == WorkerControlClient::SavePhase::failed
            && client.saveResult().error == ERROR_FILE_EXISTS && collision.loadFileAsString() == "foreign existing file" && worker.exitCode() == 0);
        r.check("pending save can be cancelled by exact client close", client.requestSave()); worker.serviceMainThread(); const auto pending = client.saveResult(); client.close();
        r.check("close preserves unknown sequence and worker identity", client.saveResult().phase == WorkerControlClient::SavePhase::unknown
            && client.saveResult().sequence == pending.sequence && client.saveResult().workerCreated == pending.workerCreated);
        InterlockedExchange(&mapping.data->stop, 1); await([&] { return worker.serviceMainThread(); });
        r.check("stop aborts pending capture without live success file", worker.exitCode() == 0 && liveSessionFile(dir, pending.sequence).getSize() == 0);
    }
    static void latencyFailure(Report& r, const juce::File& input, const juce::File& dir)
    {
        class Latency final : public EffectBase
        {
        public:
            const juce::String getName() const override { return "Audio latency publication"; }
            void prepareToPlay(double, int) override {}
            void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override { setLatencySamples(17); }
            void getStateInformation(juce::MemoryBlock& state) override { ++saves; state.setSize(4); }
            void setStateInformation(const void*, int) override {}
            int saves = 0;
        };
        {
            ProcessGraph graph;
            auto slot = std::make_unique<Slot>(); auto processor = std::make_unique<Latency>();
            auto* notification = processor.get(); notification->setLatencySamples(17);
            slot->processor = std::move(processor); graph.lanes[0]->slots.push_back(std::move(slot));
            const bool prepared = graph.prepare(48000, 256).isEmpty();
            r.check("prepared initial latency does not request another prepare", prepared && graph.pdcLatency == 17
                && !graph.repreparePending() && !graph.needsReprepare());
            if (prepared)
            {
                std::atomic<bool> finished{false};
                std::thread notify([&]
                {
                    for (int i = 0; i < 1000; ++i) { notification->setLatencySamples(23); notification->setLatencySamples(17); }
                    finished.store(true, std::memory_order_release);
                });
                while (!finished.load(std::memory_order_acquire)) { graph.repreparePending(); graph.needsReprepare(); }
                notify.join();
                r.check("cross-thread latency changes remain sticky even after returning to prepared value", graph.repreparePending()
                    && graph.needsReprepare() && graph.repreparePending() && graph.needsReprepare());
                graph.release();
                r.check("stopped prepare reads actual latency and clears old notification", graph.prepare(48000, 256).isEmpty()
                    && graph.pdcLatency == 17 && !graph.repreparePending() && !graph.needsReprepare());
                notification->updateHostDisplay(juce::AudioProcessorListener::ChangeDetails().withProgramChanged(true));
                r.check("program-only notification does not invalidate latency", !graph.repreparePending() && !graph.needsReprepare());
                notification->updateHostDisplay();
                r.check("unspecified JUCE change flags conservatively invalidate latency", graph.repreparePending() && graph.needsReprepare());
                graph.release();
                class PrepareNotification final : public EffectBase
                {
                public:
                    explicit PrepareNotification(Latency& target) : previous(target) {}
                    const juce::String getName() const override { return "Notify earlier slot during prepare"; }
                    void prepareToPlay(double, int) override { previous.setLatencySamples(23); }
                    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
                    void getStateInformation(juce::MemoryBlock&) override {}
                    void setStateInformation(const void*, int) override {}
                    Latency& previous;
                };
                auto later = std::make_unique<Slot>(); later->processor = std::make_unique<PrepareNotification>(*notification);
                graph.lanes[0]->slots.push_back(std::move(later));
                r.check("later slot prepare cannot lose earlier slot latency notification", graph.prepare(48000, 256).isEmpty()
                    && graph.repreparePending() && graph.needsReprepare());
                graph.release();
                r.check("reprepare adopts changed latency without repeated fault", graph.prepare(48000, 256).isEmpty()
                    && graph.pdcLatency == 23 && !graph.repreparePending() && !graph.needsReprepare());
            }
        }
        {
            auto graph = std::make_unique<ProcessGraph>();
            auto slot = std::make_unique<Slot>();
            auto processor = std::make_unique<Latency>();
            auto* notification = processor.get();
            const auto id = slot->instanceId;
            slot->processor = std::move(processor);
            graph->lanes[0]->slots.push_back(std::move(slot));
            const std::vector<ProcessGraph::RouteConnection> direct{
                {"INPUT", 0, "OUTPUT", 0, 0}, {"INPUT", 1, "OUTPUT", 1, 0}};
            const bool ready = graph->setRoutingConnections(direct).isEmpty() && graph->prepare(48000, 256).isEmpty();
            notification->setLatencySamples(23);
            juce::AudioBuffer<float> inputAudio(2, 256), outputAudio(2, 256);
            inputAudio.clear(); outputAudio.clear();
            inputAudio.setSample(0, 47, .125f);
            inputAudio.setSample(1, 121, -.25f);
            if (ready) graph->process(inputAudio.getArrayOfReadPointers(), 2, outputAudio.getArrayOfWritePointers(), 2, 256);
            r.check("parked plugin latency notification preserves the running direct path and samples",
                ready && graph->pdcLatency == 0 && !graph->repreparePending() && !graph->needsReprepare()
                && outputAudio.getSample(0, 47) == .125f && outputAudio.getSample(1, 121) == -.25f);

            graph->release();
            const std::vector<ProcessGraph::RouteConnection> connected{
                {"INPUT", 0, id, 0, 0}, {"INPUT", 1, id, 1, 0},
                {id, 0, "OUTPUT", 0, 0}, {id, 1, "OUTPUT", 1, 0}};
            const bool reconnected = graph->setRoutingConnections(connected).isEmpty() && graph->prepare(48000, 256).isEmpty();
            const bool adoptsLatestLatency = reconnected && graph->pdcLatency == 23 && !graph->repreparePending();
            notification->setLatencySamples(41);
            r.check("reconnecting the parked plugin adopts its latest latency and rejects subsequent changes",
                adoptsLatestLatency && graph->repreparePending() && graph->needsReprepare());
        }
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraLiveLatency"); DspWorker worker;
        bool setup = mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), input, dir.getChildFile("latency-stop.aura"), false).isEmpty();
        if (setup) { worker.signalThreadShouldExit(); setup = worker.waitForThreadToExit(3000); }
        Latency* fixture = nullptr;
        if (setup)
        {
            worker.engine.release(); auto slot = std::make_unique<Slot>(); auto processor = std::make_unique<Latency>(); fixture = processor.get();
            slot->processor = std::move(processor); worker.engine.lanes[0]->slots.clear(); worker.engine.lanes[0]->slots.push_back(std::move(slot));
            setup = worker.engine.prepare(48000, 256).isEmpty() && worker.startThread() && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        }
        WorkerControlClient client;
        setup &= client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        r.check("latency fixture prepares quiescently before actual worker restarts", setup); if (!setup) return;
        const bool requested = client.requestSave(); worker.serviceMainThread(); const auto ticket = client.saveResult().sequence;
        transport::Packet in{}; in.sequence = 1; in.count = transport::frames;
        const bool processed = transport::push(mapping.data->input, in) && await([&] { return !worker.isThreadRunning(); });
        r.check("audio-thread latency change publishes sticky fault before save fence", requested && processed && worker.exitCode() == 9
            && worker.completedSave.load() != ticket && fixture->saves == 0);
        r.check("latency fault publishes stopped-reprepare cause before ready2", processed && transport::acquire(mapping.data->ready) == 2
            && juce::String::fromUTF8(mapping.data->initializationError) == "Plugin latency or configuration changed; stopped preparation is required.");
        transport::Packet rejected;
        r.check("latency fault never publishes the block with invalid prepared alignment", !transport::pop(mapping.data->output, rejected));
        worker.serviceMainThread(); client.poll(); client.close();
        r.check("latency fault never yields a successful live file", liveSessionFile(dir, ticket).getSize() == 0);
    }
    static void clapFailures(Report& r, const juce::File& session, const juce::File& dir, const juce::File& fixture)
    {
        using Mode = void (*)(int, int); juce::DynamicLibrary dll(fixture.getFullPathName()); auto mode = reinterpret_cast<Mode>(dll.getFunction("AuraClapStateMode"));
        r.check("native CLAP fixture exposes real save failure and restart trigger", mode != nullptr); if (!mode) return;
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraLiveClap"); DspWorker worker;
        WorkerControlClient client;
        const bool setup = mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), session, dir.getChildFile("clap-stop.aura"), false).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; })
            && client.attachVerified(name + L"-Control", GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess())
            && await([&] { worker.serviceMainThread(); client.poll(); return client.current(); });
        r.check("CLAP failures exercise actual worker message/audio threads", setup); if (!setup) return;
        auto* clap = dynamic_cast<ClapPlugin*>(worker.engine.lanes[0]->slots[0]->processor.get());
        if (!clap) { r.check("loaded native CLAP adapter", false); return; }
        auto* parameter = clap->getParameters()[0]; parameter->setValueNotifyingHost(.8f);
        auto save = [&]
        {
            if (!client.requestSave()) return false; worker.serviceMainThread();
            Pump pump(mapping.data, sequence); const bool done = await([&] { worker.serviceMainThread(); client.poll(); return !client.savePending(); });
            pump.join(); sequence += pump.blocks.load(); return done && pump.valid;
        };
        mode(1, 0); r.check("actual CLAP state.save false produces failed save receipt", save()
            && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_INVALID_DATA
            && clap->getStateSaveError().isNotEmpty() && worker.exitCode() == 0 && !clap->activationFailed());
        mode(0, 0); r.check("successful CLAP retry clears operation error without sticky DSP fault", save()
            && client.saveResult().phase == WorkerControlClient::SavePhase::succeeded && clap->getStateSaveError().isEmpty() && worker.exitCode() == 0);
        juce::MemoryBlock saved; double gain = 0;
        const auto bytes = juce::JSON::parse(liveSessionFile(dir, client.saveResult().sequence))["lanes"][0]["slots"][0]["state"].toString();
        const bool decoded = saved.fromBase64Encoding(bytes) && saved.getSize() == sizeof(gain); if (decoded) std::memcpy(&gain, saved.getData(), sizeof(gain));
        r.check("active CLAP edit is flushed on real new audio block before save", decoded && std::abs(gain - 1.6) <= 2e-6);
        // Deliver one fence packet. The plugin requests restart when the
        // message thread captures state, and the idle worker may exit at once.
        mode(0, 1); bool requested = client.requestSave(); worker.serviceMainThread();
        const auto liveSave = client.saveResult();
        const bool block = nextPacket(mapping.data, sequence++);
        const bool stoppedOnRestart = await([&] { return worker.serviceMainThread(); });
        client.poll();
        r.check("save-triggered reprepare preserves its rejection after the worker closes", requested && block && stoppedOnRestart
            && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_INVALID_STATE
            && client.saveResult().sequence == liveSave.sequence && client.saveResult().workerCreated == liveSave.workerCreated
            && !readLiveSessionReceipt(liveSessionFile(dir, liveSave.sequence), liveSave.sequence, liveSave.workerPid, liveSave.workerCreated));
        mode(0, 0); r.check("an idle DSP still observes retained reprepare fault", !worker.isThreadRunning() && worker.exitCode() == 9
            && clap->restartPending() && worker.engine.repreparePending());
        worker.serviceMainThread(); client.close();
        const auto stopped = dir.getChildFile("clap-stop.aura");
        r.check("clean stopped CLAP restart retains fault9 with completed capture receipt", worker.exitCode() == 9
            && readReprepareReceipt(stopped, GetCurrentProcessId()));
        ProcessGraph restored; PluginLibrary plugins;
        r.check("saved CLAP restart session reloads and prepares fresh without reprepare loop", restored.loadSession(juce::JSON::parse(stopped), plugins).isEmpty()
            && restored.prepare(48000, 256).isEmpty() && !restored.needsReprepare()
            && std::abs(restored.lanes[0]->slots[0]->processor->getParameters()[0]->getValue() - .8f) <= 2e-6);
        restored.release();
    }
    static void clapProcessFailure(Report& r, const juce::File& session, const juce::File& dir, const juce::File& fixture)
    {
        using Mode = void (*)(int, int); juce::DynamicLibrary dll(fixture.getFullPathName());
        auto mode = reinterpret_cast<Mode>(dll.getFunction("AuraClapStateMode"));
        if (!mode) { r.check("CLAP processing-failure fixture exists", false); return; }
        mode(0, 0);
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraClapProcessFault");
        DspWorker worker; const auto stopped = dir.getChildFile("process-fault.aura");
        const bool ready = mapping.open(name, true)
            && worker.initialise(juce::String(name.c_str()), session, stopped, false).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        r.check("CLAP processing fault starts real healthy audio thread", ready && !worker.engine.hasPluginFailure());
        if (!ready) return;
        auto* plugin = worker.engine.lanes[0]->slots[0]->processor.get();
        // The native fixture returns CLAP_PROCESS_ERROR above plain gain1.9.
        plugin->getParameters()[0]->setValueNotifyingHost(.99f);
        transport::Packet input{}, output; input.sequence = 1; input.count = transport::frames;
        for (auto& channel : input.audio) channel.fill(.2f);
        const bool ended = transport::push(mapping.data->input, input)
            && await([&] { return !worker.isThreadRunning(); });
        r.check("CLAP processing fault stops worker9 and publishes no invalid block", ended && worker.exitCode() == 9
            && transport::acquire(mapping.data->ready) == 2 && !transport::pop(mapping.data->output, output));
        r.check("CLAP audio predicate and control diagnostic agree after real fault", ended && worker.engine.hasPluginFailure()
            && worker.engine.pluginFailure() == "CLAP audio processing or topology failed");
        const bool finalized = await([&] { return worker.serviceMainThread(); });
        r.check("CLAP processing fault is not a successful reprepare capture", finalized && worker.exitCode() == 9
            && !readReprepareReceipt(stopped, GetCurrentProcessId()));
    }
    static void stoppedReprepare(Report& r, const juce::File& session, const juce::File& dir, const juce::File& fixture, int failure)
    {
        using Mode = void (*)(int, int); juce::DynamicLibrary dll(fixture.getFullPathName());
        auto mode = reinterpret_cast<Mode>(dll.getFunction("AuraClapStateMode")); if (!mode) { r.check("reprepare fixture mode exists", false); return; }
        mode(0, 0);
        transport::Mapping mapping; const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraStoppedReprepare"); DspWorker worker;
        const auto stopped = dir.getChildFile("stopped.aura");
        const bool ready = mapping.open(name, true) && worker.initialise(juce::String(name.c_str()), session, stopped, false).isEmpty()
            && await([&] { return transport::acquire(mapping.data->ready) == 1; });
        r.check("reprepare actual CLAP worker ready case " + juce::String(failure), ready); if (!ready) return;
        auto* plugin = worker.engine.lanes[0]->slots[0]->processor.get();
        plugin->getParameters()[0]->setValueNotifyingHost(.35f);
        plugin->setLatencySamples(17); // Same JUCE notification a quality/latency edit emits.
        transport::Packet in{}; in.sequence = 1; in.count = transport::frames;
        const bool ended = transport::push(mapping.data->input, in) && await([&] { return !worker.isThreadRunning(); });
        transport::Packet output;
        r.check("reprepare refuses invalid PCM before stopped save case " + juce::String(failure), ended && worker.exitCode() == 9
            && !transport::pop(mapping.data->output, output) && !transport::acquire(mapping.data->stop));
        // Only after DSP exit: exercise sticky9 with later state or contract failure.
        if (failure == 1) mode(1, 0);
        if (failure == 2) ++mapping.data->sampleRate;
        worker.serviceMainThread();
        const bool receipt = readReprepareReceipt(stopped, GetCurrentProcessId());
        r.check("stopped reprepare qualifies only successful capture case " + juce::String(failure), worker.exitCode() == 9 && receipt == (failure == 0));
        if (!failure)
        {
            ProcessGraph restored; PluginLibrary plugins;
            const bool loaded = restored.loadSession(juce::JSON::parse(stopped), plugins).isEmpty() && restored.prepare(48000, 256).isEmpty();
            r.check("inactive CLAP flush preserves last queued unsaved parameter for fresh prepare", loaded
                && std::abs(restored.lanes[0]->slots[0]->processor->getParameters()[0]->getValue() - .35f) <= 2e-6
                && !restored.needsReprepare());
            restored.release();
            r.check("receipt refuses foreign worker identity", !readReprepareReceipt(stopped, GetCurrentProcessId() + 1));
            auto changed = juce::JSON::parse(stopped); changed.getDynamicObject()->setProperty("reprepareMutation", true);
            stopped.replaceWithText(juce::JSON::toString(changed));
            r.check("receipt refuses shape-valid session changed after capture", session::shape(changed) && !readReprepareReceipt(stopped, GetCurrentProcessId()));
        }
        mode(0, 0);
    }
    static inline uint64_t sequence = 1;
};

juce::var runLiveSessionTests(const juce::File& executable, const juce::File& evidence)
{
    Report r; bool allRecovered = true;
    const auto directory = evidence.getChildFile("live-session-" + juce::Uuid().toString()); directory.createDirectory();
    PluginLibrary library; ProcessGraph graph; graph.protection = false;
    graph.lanes[0]->slots.push_back(library.builtin("Trim")); juce::String error;
    const auto base = directory.getChildFile("input.aura"); const auto state = graph.session(&error);
    r.check("synthetic base session uses actual ProcessGraph producer", error.isEmpty() && base.replaceWithText(juce::JSON::toString(state)));
    const auto original = base.loadFileAsString();
    const auto receiptFile = directory.getChildFile("receipt.aura"); auto receipt = state.clone();
    receipt.getDynamicObject()->setProperty("liveCapture", makeLiveCapture(UINT64_MAX, 123, UINT64_MAX));
    r.check("decimal receipt keeps complete uint64 without JSON precision loss", receiptFile.replaceWithText(juce::JSON::toString(receipt))
        && readLiveSessionReceipt(receiptFile, UINT64_MAX, 123, UINT64_MAX)
        && liveSessionFile(directory, UINT64_MAX).getFileName() == "live-session-18446744073709551615.aura");
    r.check("receipt rejects wrong sequence pid and creation identity", !readLiveSessionReceipt(receiptFile, 1, 123, UINT64_MAX)
        && !readLiveSessionReceipt(receiptFile, UINT64_MAX, 124, UINT64_MAX) && !readLiveSessionReceipt(receiptFile, UINT64_MAX, 123, 1));
    const auto validReceipt = juce::JSON::toString(receipt);
    for (const auto& tail : {" garbage", "{}", "[1]"})
    {
        receiptFile.replaceWithText(validReceipt + tail);
        r.check("receipt rejects trailing input " + juce::String(tail), !readLiveSessionReceipt(receiptFile, UINT64_MAX, 123, UINT64_MAX));
    }
    juce::MemoryBlock nul(validReceipt.toRawUTF8(), validReceipt.getNumBytesAsUTF8()); const char zero = 0; nul.append(&zero, 1);
    receiptFile.replaceWithData(nul.getData(), nul.getSize());
    r.check("receipt rejects embedded NUL even after a valid root", !readLiveSessionReceipt(receiptFile, UINT64_MAX, 123, UINT64_MAX));
    receiptFile.replaceWithText("{\"deep\":" + juce::String::repeatedString("[", 65) + "0" + juce::String::repeatedString("]", 65) + "}");
    r.check("receipt rejects excessive recursion before JUCE parse", !readLiveSessionReceipt(receiptFile, UINT64_MAX, 123, UINT64_MAX));
    receipt.getDynamicObject()->removeProperty("master"); receiptFile.replaceWithText(juce::JSON::toString(receipt));
    r.check("receipt rejects damaged session shape and missing file", !readLiveSessionReceipt(receiptFile, UINT64_MAX, 123, UINT64_MAX)
        && !readLiveSessionReceipt(directory.getChildFile("missing.aura"), 1, 123, 1));
    LiveSessionTests::bridge(r);
    for (const auto& name : {"fence", "soft", "latency", "timing"}) directory.getChildFile(name).createDirectory();
    LiveSessionTests::processingBudget(r, base, directory.getChildFile("timing"));
    LiveSessionTests::barrier(r, base, directory.getChildFile("fence"));
    LiveSessionTests::softFailures(r, base, directory.getChildFile("soft"));
    LiveSessionTests::latencyFailure(r, base, directory.getChildFile("latency"));
    for (const auto& name : {"curve-branch", "curve-master", "curve-refusal", "curve-timeout"}) directory.getChildFile(name).createDirectory();
    LiveSessionTests::curveSave(r,directory.getChildFile("curve-branch"),false,false,false);
    LiveSessionTests::curveSave(r,directory.getChildFile("curve-master"),true,false,false);
    LiveSessionTests::curveSave(r,directory.getChildFile("curve-refusal"),false,true,false);
    LiveSessionTests::curveSave(r,directory.getChildFile("curve-timeout"),false,false,true);
    for(const auto& name:{"stop-curve-branch","stop-curve-master"})directory.getChildFile(name).createDirectory();
    LiveSessionTests::curveStop(r,directory.getChildFile("stop-curve-branch"),false);
    LiveSessionTests::curveStop(r,directory.getChildFile("stop-curve-master"),true);
    for (const auto& name : {"peq-branch", "peq-master", "peq-refusal", "peq-timeout", "peq-stop", "peq-minimum"})
        directory.getChildFile(name).createDirectory();
    LiveSessionTests::parametricSave(r, directory.getChildFile("peq-branch"), false, 0);
    LiveSessionTests::parametricSave(r, directory.getChildFile("peq-master"), true, 0);
    LiveSessionTests::parametricSave(r, directory.getChildFile("peq-refusal"), false, 1);
    LiveSessionTests::parametricSave(r, directory.getChildFile("peq-timeout"), false, 2);
    LiveSessionTests::parametricSave(r, directory.getChildFile("peq-stop"), false, 3);
    LiveSessionTests::parametricSave(r, directory.getChildFile("peq-minimum"), false, 0, true);
    for (const bool shorter : {false, true})
    {
        const auto dir = directory.getChildFile(shorter ? "q-shelf-short" : "q-shelf-linear"); dir.createDirectory();
        LiveSessionTests::shelfSave(r, dir, shorter);
    }
    for (bool crash : {false, true})
    {
        const auto dir = directory.getChildFile(crash ? "crash" : "no-parent"); dir.createDirectory();
        transport::WorkerProcess owner; WorkerControlClient client;
        const bool started = owner.launch(executable.getFullPathName().toWideCharPointer(), base.getFullPathName().toWideCharPointer(), transport::WorkerProcess::Kind::graph,
            10000, crash ? std::wstring(dir.getChildFile("stopped.aura").getFullPathName().toWideCharPointer()) : std::wstring())
            && await([&] { return owner.poll().phase != transport::WorkerProcess::Phase::starting; }, 10000)
            && owner.snapshot().phase == transport::WorkerProcess::Phase::ready;
        HANDLE exact = started ? OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.snapshot().processId) : nullptr;
        bool member = false;
        const bool attached = exact && !owner.queryJobMembership(exact, member) && member
            && client.attachVerified(owner.mappingName() + L"-Control", GetCurrentProcessId(), owner.snapshot().processId, exact)
            && await([&] { client.poll(); return client.current(); });
        r.check(crash ? "exact owned child attaches before crash test" : "worker without snapshot parent still exposes verified controls", attached);
        if (attached)
        {
            const bool requested = client.requestSave(); const auto intent = client.saveResult();
            if (!crash)
                r.check("missing output parent is NOT_SUPPORTED with no fallback", requested && await([&] { client.poll(); return !client.savePending(); })
                    && client.saveResult().phase == WorkerControlClient::SavePhase::failed && client.saveResult().error == ERROR_NOT_SUPPORTED);
            else
            {
                const auto file = liveSessionFile(dir, intent.sequence);
                const bool pending = requested && await([&] { client.poll(); return file.existsAsFile(); }) && client.savePending();
                const bool killed = pending && TerminateProcess(exact, 23) && await([&] { return WaitForSingleObject(exact, 0) == WAIT_OBJECT_0; });
                client.poll();
                r.check("actual owned crash preserves unknown receipt and identity", killed && client.saveResult().phase == WorkerControlClient::SavePhase::unknown
                    && client.saveResult().sequence == intent.sequence && client.saveResult().workerCreated == intent.workerCreated);
                r.check("crash cannot publish valid file despite reserved destination", killed && !readLiveSessionReceipt(file, intent.sequence, intent.workerPid, intent.workerCreated));
            }
        }
        owner.stop(); allRecovered &= owner.snapshot().cleanupComplete;
        r.check(crash ? "crashed exact owned worker is fully reclaimed" : "unsupported save leaves healthy worker able to stop normally",
            owner.snapshot().cleanupComplete && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == (crash ? 23u : 0u));
        client.close(); if (exact) CloseHandle(exact);
    }
#if AURA_CONTROL_FORMAT_FIXTURES
    const juce::File build(AURA_CONTROL_FIXTURE_ROOT);
    const std::array<juce::File, 3> fixtures{build.getChildFile("AuraProbe_artefacts/Release/VST3/Aura Probe.vst3"),
        build.getChildFile("AuraProbe_artefacts/Release/LV2/Aura Probe.lv2"), build.getChildFile("Release/AuraClapProbe.clap")};
    for (size_t format = 0; format < fixtures.size(); ++format)
    {
        const auto dir = directory.getChildFile("format-" + juce::String(int(format))); dir.createDirectory();
        PluginLibrary plugins; ProcessGraph setup; setup.protection = false; bool found = false;
        for (const auto& d : plugins.scan(fixtures[format]))
        {
            if (d.name.contains("Mono")) continue;
            auto slot = plugins.create(d, 48000, 256, fixtures[format].getFullPathName());
            if (slot && slot->processor) { setup.lanes[0]->slots.push_back(std::move(slot)); found = true; break; }
        }
        const auto file = dir.getChildFile("format-input.aura"); error.clear(); const auto session = setup.session(&error);
        r.check("native format session created " + juce::String(int(format)), found && error.isEmpty() && file.replaceWithText(juce::JSON::toString(session)));
        if (!found) continue;
        if (format == 2)
        {
            LiveSessionTests::clapFailures(r, file, dir, fixtures[format]);
            LiveSessionTests::clapProcessFailure(r, file, dir, fixtures[format]);
            for (int failure = 0; failure < 3; ++failure)
            {
                const auto stoppedDir = dir.getChildFile("reprepare-" + juce::String(failure)); stoppedDir.createDirectory();
                LiveSessionTests::stoppedReprepare(r, file, stoppedDir, fixtures[format], failure);
            }
        }
        // In-process CLAP failure test uses same directory but separate filenames;
        // child live tickets start1. Give each actual child its own fresh parent.
        const auto childDir = dir.getChildFile("owned"); childDir.createDirectory();
        transport::WorkerProcess owner; WorkerControlClient client;
        bool ready = owner.launch(executable.getFullPathName().toWideCharPointer(), file.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, childDir.getChildFile("stopped.aura").getFullPathName().toWideCharPointer())
            && await([&] { return owner.poll().phase != transport::WorkerProcess::Phase::starting; }, 10000)
            && owner.snapshot().phase == transport::WorkerProcess::Phase::ready;
        HANDLE exact = ready ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.snapshot().processId) : nullptr;
        bool member = false;
        ready &= exact && !owner.queryJobMembership(exact, member) && member && client.attachVerified(owner.mappingName() + L"-Control", GetCurrentProcessId(), owner.snapshot().processId, exact)
            && await([&] { client.poll(); return client.current(); });
        r.check("owned native format worker verifies real control identity " + juce::String(int(format)), ready);
        juce::File captured;
        if (ready)
        {
            const bool queued = client.send({0, control::Op::gainDb, 0, 0, -6.020599913}) && client.requestSave();
            Sleep(200); client.poll();
            r.check("worker cannot save without a new real block " + juce::String(int(format)), queued && client.savePending());
            const auto result = client.saveResult(); captured = liveSessionFile(childDir, result.sequence);
            Pump pump(owner.channel()); const bool completed = await([&] { client.poll(); return !client.savePending(); });
            const bool continued = await([&] { return pump.blocks.load() >= 12; }); pump.join();
            r.check("native live save ack contains actual closed matching file " + juce::String(int(format)), completed
                && client.saveResult().phase == WorkerControlClient::SavePhase::succeeded
                && readLiveSessionReceipt(captured, result.sequence, result.workerPid, result.workerCreated));
            r.check("capture keeps worker audio running with applied prior gain " + juce::String(int(format)), continued && pump.valid && samplesNear(pump.last.load(), .05f));
            r.check("original plugin session input is never overwritten " + juce::String(int(format)), file.loadFileAsString() == juce::JSON::toString(session));
        }
        const bool stopped = owner.stop(); allRecovered &= owner.snapshot().cleanupComplete;
        r.check("owned worker reclaims exact HANDLE after live save " + juce::String(int(format)), stopped && owner.snapshot().cleanupComplete
            && !owner.snapshot().forced && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 0 && exact && WaitForSingleObject(exact, 0) == WAIT_OBJECT_0);
        client.close(); if (exact) CloseHandle(exact);
        if (captured.existsAsFile() && captured.getSize() > 0)
        {
            transport::WorkerProcess fresh; const bool up = fresh.launch(executable.getFullPathName().toWideCharPointer(), captured.getFullPathName().toWideCharPointer())
                && await([&] { return fresh.poll().phase != transport::WorkerProcess::Phase::starting; }, 10000)
                && fresh.snapshot().phase == transport::WorkerProcess::Phase::ready;
            bool output = false;
            if (up) { Pump pump(fresh.channel()); output = await([&] { return pump.blocks.load() >= 12; }) && pump.valid && samplesNear(pump.last.load(), .05f); pump.join(); }
            r.check("fresh native format worker restores live state audio " + juce::String(int(format)), output);
            fresh.stop(); allRecovered &= fresh.snapshot().cleanupComplete;
        }
        else r.check("fresh native format worker restores live state audio " + juce::String(int(format)), false);
    }
#endif
    r.check("base input remains unchanged after all captures", base.loadFileAsString() == original);
    auto* result = new juce::DynamicObject(); result->setProperty("suite", "live worker save and receipts"); result->setProperty("count", r.cases.size());
    result->setProperty("failed", r.failures); result->setProperty("cases", juce::var(r.cases)); result->setProperty("allRecovered", allRecovered);
    result->setProperty("hardwareStreamsStarted", false); return juce::var(result);
}
}
