#include "transport/DeadlinePipeline.h"
#include "transport/WasapiBackend.h"
#include "transport/RenderQuantum.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>
using namespace aura::transport;
namespace
{
float identitySample(uint64_t sequence, uint32_t frame, int channel)
{
    return channel == 0 ? float(sequence * 17 + frame * 3) / 4096.f
                        : -float(sequence * 29 + frame * 5 + 7) / 8192.f;
}
template<class Check> void identityCases(Check&& check)
{
    using State = DeadlinePipeline::CallIdentity::State;
    auto plain = std::make_unique<Shared>(), observed = std::make_unique<Shared>();
    plain->ready = observed->ready = 1;
    DeadlinePipeline off, on;
    bool healthy = off.prepare(*plain, 3) && on.prepare(*observed, 3);
    on.enableIdentity(true);
    std::array<std::array<float, frames>, 2> input{}, a{}, b{};
    const float* in[]{input[0].data(), input[1].data()};
    float* first[]{a[0].data(), a[1].data()}, *second[]{b[0].data(), b[1].data()};
    bool priming = true, exact = true, same = true, older = false, workerExact = true;
    for (uint64_t sequence = 1; sequence <= 12; ++sequence)
    {
        for (int c = 0; c < 2; ++c) for (uint32_t n = 0; n < frames; ++n)
            input[c][n] = identitySample(sequence, n, c);
        healthy &= off.process(in, first) && on.process(in, second);
        same &= std::memcmp(a.data(), b.data(), sizeof(a)) == 0;
        const auto id = on.callIdentity();
        exact &= id.called && id.inputPublished && id.inputSequence == sequence;
        if (sequence <= 3)
            priming &= id.state == State::priming && !id.outputAccepted && !id.outputSequence;
        else
        {
            exact &= id.state == State::accepted && id.outputAccepted && id.outputSequence == sequence - 3;
            for (int c = 0; c < 2; ++c) for (uint32_t n = 0; n < frames; ++n)
                exact &= b[c][n] == identitySample(sequence - 3, n, c) * (c == 0 ? .5f : -.25f);
            if (sequence == 4) older = id.inputSequence == 4 && id.outputSequence == 1 && b[0][0] != input[0][0];
        }
        for (auto* channel : {plain.get(), observed.get()})
        {
            Packet packet;
            workerExact &= pop(channel->input, packet) && packet.sequence == sequence;
            for (int c = 0; c < 2; ++c) for (uint32_t n = 0; n < frames; ++n)
            {
                workerExact &= packet.audio[c][n] == identitySample(sequence, n, c);
                packet.audio[c][n] *= c == 0 ? .5f : -.25f;
            }
            workerExact &= push(channel->output, packet);
        }
    }
    check("identity actual ring worker preserves unequal per-sequence stereo PCM", healthy && workerExact && exact);
    check("identity q4 publishes input4 while accepting actual output1", older);
    check("identity priming has published input but no accepted output", priming);
    check("identity opt-in and opt-out keep complete PCM bit identical", same && off.callIdentity().state == State::disabled
        && !off.callIdentity().called && !off.callIdentity().inputPublished && !off.callIdentity().outputAccepted);
    check("identity observation alone never enables existing QPC timing", on.timingInputSequence() == 0
        && on.timingInputPushQpc() == 0 && !on.firstDeadlineMiss().present);
    on.clearIdentity();
    check("identity skipped outer processing cannot reuse accepted output", on.callIdentity().state == State::absent
        && !on.callIdentity().called && !on.callIdentity().inputPublished && !on.callIdentity().outputAccepted
        && !on.callIdentity().inputSequence && !on.callIdentity().outputSequence);
    bool drained = true;
    for (int n = 0; n < 3; ++n) drained &= on.process(in, second);
    const bool missed = !on.process(in, second); const auto miss = on.callIdentity();
    check("identity deadline miss retains current publication without stale accepted output", drained && missed
        && miss.state == State::faulted && miss.called && miss.inputPublished && miss.inputSequence == 16
        && !miss.outputAccepted && !miss.outputSequence);
    const bool latched = !on.process(in, second); const auto fault = on.callIdentity();
    check("identity latched fault has no new input publication or output acceptance", latched && fault.called
        && fault.state == State::faulted && !fault.inputPublished && !fault.outputAccepted
        && !fault.inputSequence && !fault.outputSequence);
    on.abort(second);
    check("identity abort cannot inherit prior call publication", on.callIdentity().state == State::faulted
        && !on.callIdentity().called && !on.callIdentity().inputPublished && !on.callIdentity().outputAccepted);
    on.detach(); const auto detached = on.callIdentity(); const auto writes = acquire(observed->input.write);
    const bool noAccess = !on.process(in, second);
    check("identity detach clears prior packet and prevents further ring publication", detached.state == State::detached
        && !detached.called && !detached.inputPublished && !detached.outputAccepted && noAccess
        && acquire(observed->input.write) == writes && on.callIdentity().state == State::detached
        && !on.callIdentity().inputPublished && !on.callIdentity().outputAccepted);
    for (int defect = 0; defect < 4; ++defect)
    {
        auto channel = std::make_unique<Shared>(); channel->ready = 1;
        DeadlinePipeline pipeline; bool ready = pipeline.prepare(*channel, 1); pipeline.enableIdentity(true);
        ready &= pipeline.process(in, second); Packet packet; ready &= pop(channel->input, packet);
        if (defect == 0) packet.flags = 1;
        if (defect == 1) --packet.count;
        if (defect == 2) packet.audio[1][17] = std::numeric_limits<float>::quiet_NaN();
        if (defect == 3) packet.sequence += 9;
        ready &= push(channel->output, packet);
        const bool rejected = !pipeline.process(in, second); const auto id = pipeline.callIdentity();
        check("identity malformed or future packet never becomes accepted output " + std::to_string(defect), ready && rejected
            && id.state == State::faulted && id.inputPublished && id.inputSequence == 2
            && !id.outputAccepted && !id.outputSequence);
    }
    auto notify = std::make_unique<Shared>(); notify->ready = 1;
    DeadlinePipeline notification; notification.prepare(*notify, 3, 101, INVALID_HANDLE_VALUE); notification.enableIdentity(true);
    const bool notifyFailed = !notification.process(in, second); Packet published;
    const bool irreversible = pop(notify->input, published);
    check("identity retains actual ring publication when later notification fails", notifyFailed && irreversible
        && published.sequence == 101 && notification.callIdentity().state == State::faulted
        && notification.callIdentity().inputPublished && notification.callIdentity().inputSequence == 101
        && !notification.callIdentity().outputAccepted);
    auto absent = std::make_unique<Shared>(); absent->ready = 0;
    DeadlinePipeline missing; missing.prepare(*absent, 3); missing.enableIdentity(true);
    check("identity unavailable worker cannot fabricate publication", !missing.process(in, second)
        && !missing.callIdentity().inputPublished && !missing.callIdentity().outputAccepted && !acquire(absent->input.write));
    on.enableIdentity(false);
    check("identity disabling removes all retained validity", on.callIdentity().state == State::disabled
        && !on.callIdentity().called && !on.callIdentity().inputPublished && !on.callIdentity().outputAccepted);
}
}
int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) return 2;
    struct Result { std::string name; bool pass; };
    std::vector<Result> results;
    auto check = [&](std::string name, bool pass) { results.push_back({std::move(name), pass}); };
    identityCases(check);
#if !defined(AURA_PIPELINE_IDENTITY_ONLY)
    auto shared = std::make_unique<Shared>(); shared->ready = 1;
    DeadlinePipeline pipeline;
    std::array<std::array<float,frames>,2> input{}, output{};
    const float* in[2]{input[0].data(),input[1].data()};
    float* out[2]{output[0].data(),output[1].data()};
    auto zero = [&] { for (const auto& c : output) for (float x : c) if (x != 0) return false; return true; };
    check("reject zero or unbounded delay", !pipeline.prepare(*shared,0) && !pipeline.prepare(*shared,capacity));
    check("prepare fixed 3-quantum latency", pipeline.prepare(*shared,3) && pipeline.latencyFrames() == 768);
    bool exact = true, warmup = true;
    // The fake worker completes packets BETWEEN callbacks; not OS deadline proof.
    for (uint64_t n = 0; n < 1000; ++n)
    {
        for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < frames; ++i) input[c][i] = float(n + c + i) / 2048;
        exact &= pipeline.process(in,out);
        if (n < 3) warmup &= zero() && pipeline.acceptedOutputs() == 0;
        else for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < frames; ++i) exact &= output[c][i] == float(n - 3 + c + i) / 4096;
        Packet packet;
        if (pop(shared->input,packet))
        {
            for (auto& channel : packet.audio) for (float& x : channel) x *= .5f;
            exact &= push(shared->output,packet);
        }
        else exact = false;
    }
    check("startup reserves delay as silence",warmup);
    check("1000 continuous callbacks preserve samples and sequence",exact);
    check("warmup silence is excluded from accepted DSP outputs",pipeline.acceptedOutputs() == 997);
    check("no deadlines missed",pipeline.deadlineMisses() == 0 && !pipeline.faulted());
    check("admit full 3-quantum device burst",pipeline.acceptsBurst(768));
    check("16-frame endpoint drain includes queued frames and complete ramp",aura::WasapiBackend::faultDrainFrames(16) == 80);
    check("32-frame endpoint drain includes complete ramp",aura::WasapiBackend::faultDrainFrames(32) == 96);
    check("ordinary endpoint preserves conservative two-buffer drain",aura::WasapiBackend::faultDrainFrames(256) == 512);
    check("invalid endpoint drain size rejects",aura::WasapiBackend::faultDrainFrames(0) == 0 && aura::WasapiBackend::faultDrainFrames(8193) == 0);
    check("reject unsafe 4 8 and 32 quantum device bursts",!pipeline.acceptsBurst(1024) && !pipeline.acceptsBurst(2048) && !pipeline.acceptsBurst(8192));
    const auto minimum = aura::WasapiBackend::requiredPrefill(480,48000,48000);
    check("non-quantum device burst reserves rounded read and ratio ceiling",minimum == 641 && minimum > 608);
    aura::ClockBridge bridge;
    std::array<std::array<float,1024>,2> prefill{};
    std::array<std::array<float,256>,2> bridgeOut{};
    float* bridgeChannels[2]{bridgeOut[0].data(),bridgeOut[1].data()};
    const float* priming[2]{prefill[0].data(),prefill[1].data()};
    const bool prepared = bridge.prepare(48000,48000,1024,minimum) && bridge.push(priming,minimum);
    check("exact minimum prefill covers two whole reads for 480-frame event",prepared && bridge.render(bridgeChannels,256) && bridge.render(bridgeChannels,256));
    Packet discarded; while(pop(shared->output,discarded)) {}
    Packet future; future.sequence = 1001; future.count = frames; future.audio[0].fill(1); future.audio[1].fill(1); push(shared->output,future);
    const float previous = output[0][frames-1];
    check("future result cannot fill missed deadline", !pipeline.process(in,out) && pipeline.faulted() && pipeline.deadlineMisses() == 1);
    check("fault ramps last accepted value to zero",output[0][0] == previous * (63.0f/64) && output[0][63] == 0 && output[0][frames-1] == 0);
    check("late recovery never resumes audio",!pipeline.process(in,out) && zero());
    check("fault and late results do not increment accepted DSP outputs",pipeline.acceptedOutputs() == 997);
    auto malformed = [&](uint32_t count, uint32_t flags, bool nan)
    {
        auto fresh = std::make_unique<Shared>(); fresh->ready = 1;
        DeadlinePipeline p; p.prepare(*fresh,1); p.process(in,out); Packet submitted; pop(fresh->input,submitted);
        submitted.count = count; submitted.flags = flags;
        if (nan) submitted.audio[0][0] = std::numeric_limits<float>::quiet_NaN();
        push(fresh->output,submitted); return !p.process(in,out) && p.faulted() && zero();
    };
    check("short worker packet fails closed",malformed(127,0,false));
    check("worker flags fail closed",malformed(frames,1,false));
    check("nonfinite worker sample fails closed",malformed(frames,0,true));
    // Fixed callback bursts: the worker completes only between whole bursts,
    // never synchronously between their component quanta. Check sequence delay,
    // queue high water and unchanged fault containment at the expanded limit.
    for (const uint32_t reserve : {28u, maximumReservedQuanta})
    {
        auto channel = std::make_unique<Shared>(); channel->ready=1;
        DeadlinePipeline p; bool correct=p.prepare(*channel,reserve); uint32_t peakQueued=0;
        for (uint64_t n=1; n<=512 && correct; ++n)
        {
            input[0].fill(float(n)*.001f); input[1].fill(-float(n)*.001f);
            correct &= p.process(in,out);
            for(uint32_t i=0;i<frames;++i)
                correct &= output[0][i] == (n<=reserve ? 0.0f : float(n-reserve)*.001f)
                    && output[1][i] == (n<=reserve ? 0.0f : -float(n-reserve)*.001f);
            if (n%8==0)
            {
                Packet ticket;
                while(pop(channel->input,ticket)) correct &= push(channel->output,ticket);
                peakQueued=std::max(peakQueued,acquire(channel->output.write)-acquire(channel->output.read));
            }
        }
        check("expanded reserve preserves exact stereo source sequence across eight-quantum bursts", correct
            && p.acceptedOutputs()==512-reserve && p.deadlineMisses()==0 && p.lateDropped()==0
            && peakQueued<=reserve+7 && p.acceptsBurst(1920) && !p.acceptsBurst((reserve+1)*frames));
        check("expanded reserve rejects half-ring depth", !p.prepare(*channel,maximumReservedQuanta+1));
        // Hold the worker after the completed stream: eventual miss must still
        // latch silence rather than waiting or silently increasing latency.
        for(uint32_t n=0;n<=reserve && !p.faulted();++n) p.process(in,out);
        check("expanded reserve retains deadline fault latch",p.faulted() && p.deadlineMisses()==1);
    }
    auto fresh = std::make_unique<Shared>(); fresh->ready=1;
    DeadlinePipeline bounded; bounded.prepare(*fresh,7);
    for (uint32_t n=0;n<capacity;++n) { Packet p; p.count=frames; push(fresh->input,p); }
    check("full queue never waits",!bounded.process(in,out) && bounded.faulted() && zero());
    fresh = std::make_unique<Shared>(); fresh->ready=0; DeadlinePipeline absent; absent.prepare(*fresh);
    check("absent worker returns silence",!absent.process(in,out) && zero());
    fresh->ready=1; DeadlinePipeline aborted; aborted.prepare(*fresh,1);
    aborted.process(in,out); Packet accepted; pop(fresh->input,accepted); push(fresh->output,accepted); aborted.process(in,out);
    const float lastAccepted = output[0][frames-1]; aborted.abort(out);
    check("capture fault uses bounded ramp without worker wait",aborted.faulted() && output[0][0]==lastAccepted*(63.0f/64) && output[0][63]==0);
    check("external abort latches silence",!aborted.process(in,out) && zero());
    fresh = std::make_unique<Shared>(); fresh->ready=1; DeadlinePipeline invalid; invalid.prepare(*fresh); input[0][7] = std::numeric_limits<float>::infinity();
    check("nonfinite input is not partly committed",!invalid.process(in,out) && acquire(fresh->input.write)==0 && zero());
    auto primingControl = [&](int32_t external, int32_t capture, LONG ready, bool drain)
    {
        auto channel = std::make_unique<Shared>(); channel->ready = ready;
        aura::ClockBridge unprimed; unprimed.prepare(48000,48000,256,512);
        DeadlinePipeline p; p.prepare(*channel,3);
        const auto result = renderQuantum(unprimed,p,*channel,external,capture,drain,out,in,out);
        return result.drain && !result.processedOutput && result.error == (FAILED(external) ? external : FAILED(capture) ? capture
            : ready != 1 ? HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE) : S_OK)
            && p.faulted() && p.acceptedOutputs() == 0 && acquire(channel->input.write) == 0 && zero();
    };
    check("external worker death aborts before SRC priming",primingControl(E_FAIL,0,1,false));
    check("worker ready2 aborts before SRC priming",primingControl(0,0,2,false));
    check("worker clean unexpected exit aborts before SRC priming",primingControl(0,0,0,false));
    check("capture fault outranks requested normal stop while priming",primingControl(0,E_INVALIDARG,1,true));
    check("normal stop while priming drains without fabricated error",primingControl(0,0,1,true));
    {
        auto channel=std::make_unique<Shared>(); channel->ready=1; channel->ownerPid=GetCurrentProcessId();
        channel->sampleRate=channel->preparedSampleRate=48000; channel->historyKind=HistoryKind::finite;
        aura::ClockBridge recoveringClock; GraphHandoff recoveringGraph;
        std::array<float,2048> sourceL{},sourceR{};sourceL.fill(.5f);sourceR.fill(.5f);
        const float* source[]{sourceL.data(),sourceR.data()};
        const float* bridged[]{bridgeOut[0].data(),bridgeOut[1].data()};
        bool ok=recoveringClock.prepare(48000,48000,4096,1024,false,true)
            && recoveringClock.push(source,2048)&&recoveringGraph.prepare(*channel,3,48000);
        float state[2]{};float firstTail=0,secondTail=0;
        for(uint64_t n=0;n<20;++n)
        {
            if(n>=9) ok &= recoveringClock.push(source,n==9?512:256);
            const auto result=renderHandoffQuantum(recoveringClock,recoveringGraph,0,0,false,bridgeChannels,bridged,out);
            ok &= !result.drain&&result.error==0;
            Packet packet;ok &= pop(channel->input,packet)&&packet.sequence==n+1;
            // A persistent stateful DSP oracle completes between callbacks.
            // Second synthetic quantum is exactly zero, so its tail has a
            // closed-form decay independent of the SRC or recovery code.
            for(int c=0;c<2;++c) for(uint32_t i=0;i<frames;++i)
            {state[c]=.999f*state[c]+.001f*packet.audio[c][i];packet.audio[c][i]=state[c];}
            ok &= push(channel->output,packet);
            if(n==10)firstTail=output[0][frames-1];
            if(n==11)secondTail=output[0][frames-1];
        }
        check("recoverable SRC shortage preserves graph worker sequence and DSP tail",ok
            &&recoveringClock.diagnostics().recoveryEpisodes==1&&recoveringClock.diagnostics().insertedOutputFrames==512
            &&recoveringGraph.deadlineMisses()==0&&firstTail>0&&secondTail>0
            &&std::abs(double(secondTail)-double(firstTail)*std::pow(double(.999f),256))<1e-6);
    }
    fresh = std::make_unique<Shared>(); fresh->ready=1;
    aura::ClockBridge unprimed; unprimed.prepare(48000,48000,256,512); DeadlinePipeline quiet; quiet.prepare(*fresh,3);
    const auto primingQuantum = renderQuantum(unprimed,quiet,*fresh,0,0,false,out,in,out);
    check("ordinary priming is silent without fault or DSP publication",!primingQuantum.drain && !primingQuantum.processedOutput && !quiet.faulted()
        && quiet.acceptedOutputs()==0 && acquire(fresh->input.write)==0 && zero());
    input[0][7] = 0; // Earlier nonfinite-input test intentionally changed this sample.
    {
        auto channel=std::make_unique<Shared>();channel->ready=1;
        channel->sampleRate=channel->preparedSampleRate=44100;
        aura::CaptureClockBridge converted;DeadlinePipeline graph;
        std::array<float,8192> rawL{},rawR{};rawL.fill(.125f);rawR.fill(-.25f);
        const float* raw[]{rawL.data(),rawR.data()};
        const float* processedInput[]{bridgeOut[0].data(),bridgeOut[1].data()};
        // Channel fields declare 44100 Hz. Pipeline's third argument is the
        // first worker sequence, so retain the default 1 rather than the rate.
        bool ok=converted.prepare(192000,44100,8192,16384,true,false,false,false,true)
            && converted.push(raw,8192) && converted.push(raw,8192) && graph.prepare(*channel,3);
        bool received=false;
        for(uint64_t n=0;n<8;++n)
        {
            ok &= converted.pushCapturePacket(raw,1120);
            aura::ClockBridge::SourceObservation source;
            const auto result=renderQuantum(converted,graph,*channel,0,0,false,bridgeChannels,processedInput,out,&source);
            ok &= !result.drain && result.error==0 && source.sourceBacked && source.nominalRatio==1;
            Packet request;ok &= pop(channel->input,request) && request.sequence==n+1;
            ok &= push(channel->output,request);received |= result.processedOutput;
        }
        check("actual render policy hands high-rate fixed SRC into unchanged44100 graph packets",ok&&received
            && converted.metadata().fixedSrcActive && converted.diagnostics().insertedOutputFrames==0
            && graph.deadlineMisses()==0 && graph.lateDropped()==0);
    }
    fresh = std::make_unique<Shared>(); fresh->ready = 1;
    DeadlinePipeline disabledTiming; disabledTiming.prepare(*fresh, 1);
    disabledTiming.process(in, out); disabledTiming.process(in, out);
    check("default-off deadline timing retains no QPC or miss record", !disabledTiming.firstDeadlineMiss().present
        && disabledTiming.timingInputSequence() == 0 && disabledTiming.timingInputPushQpc() == 0);
    fresh = std::make_unique<Shared>(); fresh->ready = 1;
    DeadlinePipeline timed; timed.prepare(*fresh, 7); timed.enableTiming(true);
    bool sevenWarmup = true;
    for (uint32_t n = 0; n < 7; ++n) sevenWarmup &= timed.process(in, out);
    const bool missed = !timed.process(in, out);
    const auto firstMiss = timed.firstDeadlineMiss();
    check("optional first miss matches due sequence and enqueued input", sevenWarmup && missed && firstMiss.present
        && firstMiss.inputSequence == 8 && firstMiss.expectedSequence == 1 && !firstMiss.foundOutput);
    check("deadline check QPC bracket and after-publication input time are retained", firstMiss.inputPushQpc > 0
        && firstMiss.checkBeginQpc >= firstMiss.inputPushQpc && firstMiss.checkEndQpc >= firstMiss.checkBeginQpc);
    check("first miss records empty output and independently sampled ring indices", firstMiss.inputRead == 0
        && firstMiss.inputWrite == 8 && firstMiss.outputRead == 0 && firstMiss.outputWrite == 0
        && !firstMiss.hasOutputHead && firstMiss.ready == 1 && firstMiss.stop == 0);
    timed.process(in, out);
    check("first miss freezes through later failed quanta", timed.firstDeadlineMiss().checkBeginQpc == firstMiss.checkBeginQpc
        && timed.firstDeadlineMiss().checkEndQpc == firstMiss.checkEndQpc && timed.firstDeadlineMiss().expectedSequence == 1);
    timed.prepare(*fresh, 7);
    check("prepare clears diagnostics and restores timing default-off", !timed.firstDeadlineMiss().present
        && timed.timingInputSequence() == 0 && timed.timingInputPushQpc() == 0);
    fresh = std::make_unique<Shared>(); fresh->ready = 1;
    DeadlinePipeline futureTiming; futureTiming.prepare(*fresh, 1); futureTiming.enableTiming(true); futureTiming.process(in, out);
    Packet futureTimingPacket; futureTimingPacket.count = frames; futureTimingPacket.sequence = 9; push(fresh->output, futureTimingPacket);
    futureTiming.process(in, out);
    check("published future head is distinct from empty output", futureTiming.firstDeadlineMiss().hasOutputHead
        && futureTiming.firstDeadlineMiss().outputHeadSequence == 9 && !futureTiming.firstDeadlineMiss().foundOutput);
    WorkerTimingTail workerTail;
    const uint64_t largeSequence = uint64_t(1) << 53;
    for (uint32_t i = 0; i < 40; ++i)
    {
        auto& block = workerTail.append(largeSequence + i, i * 10);
        block.processStartQpc = i * 10 + 1; block.processEndQpc = i * 10 + 2;
        block.pushBeginQpc = i * 10 + 3; block.pushQpc = i * 10 + 4;
    }
    check("worker tail wraps in sequence order without losing uint64 precision", workerTail.count() == 32 && workerTail.total == 40
        && workerTail.oldest(0).sequence == largeSequence + 8 && workerTail.oldest(31).sequence == largeSequence + 39);
    check("worker pop process and output publication brackets stay paired", workerTail.oldest(0).popQpc == 80
        && workerTail.oldest(0).processEndQpc == 82 && workerTail.oldest(0).pushBeginQpc == 83 && workerTail.oldest(0).pushQpc == 84);
    RenderTimingTail renderTail;
    check("render tail default-off neither appends nor advances", renderTail.appendCallback(1, 2, 3, 512) == nullptr
        && renderTail.callbackTotal == 0 && renderTail.quantumTotal == 0);
    renderTail.enabled = true;
    for (uint32_t i = 0; i < 40; ++i)
    {
        auto* callback = renderTail.appendCallback(i * 10, i * 10 + 1, i * 10 + 2, 512,
            {true, largeSequence + i, 384000, largeSequence + 1000 + i,
                i == 39 ? S_FALSE : i == 38 ? E_FAIL : S_OK});
        callback->releaseQpc = i * 10 + 9;
        renderTail.appendQuantum({callback->callback, largeSequence + i, 0, i * 10 + 3, i * 10 + 4, i * 10 + 5, true, false});
    }
    check("render callback and quantum tails retain chronological fixed bounds", renderTail.callbackCount() == 16
        && renderTail.quantumCount() == 32 && renderTail.oldestCallback(0).callback == 25
        && renderTail.oldestQuantum(0).inputSequence == largeSequence + 8);
    check("render clock tail preserves independent units and uint64 precision across wrap",
        renderTail.oldestCallback(0).clock.queried && renderTail.oldestCallback(0).clock.position == largeSequence + 24
        && renderTail.oldestCallback(15).clock.frequency == 384000
        && renderTail.oldestCallback(15).clock.deviceQpc100ns == largeSequence + 1039);
    check("render clock tail retains inaccurate and failed readings without promoting success",
        renderTail.oldestCallback(14).clock.result == E_FAIL && renderTail.oldestCallback(15).clock.result == S_FALSE);
    RenderTimingTail absentClock; absentClock.enabled = true;
    absentClock.appendCallback(1, 2, 3, 512, {true, largeSequence, 48000, largeSequence + 7, S_OK});
    for (uint32_t i = 0; i < absentClock.callbackCapacity; ++i) absentClock.appendCallback(4, 5, 6, 512);
    check("unqueried callback never inherits an overwritten hardware observation",
        !absentClock.oldestCallback(15).clock.queried && absentClock.oldestCallback(15).clock.position == 0
        && absentClock.oldestCallback(15).clock.frequency == 0 && absentClock.oldestCallback(15).clock.deviceQpc100ns == 0);
    renderTail.firstMiss = firstMiss; renderTail.frozen = true;
    renderTail.appendQuantum({});
    check("first-miss render tail survives fault drain callbacks", renderTail.appendCallback(500, 501, 502, 512) == nullptr
        && renderTail.quantumTotal == 40 && renderTail.callbackTotal == 40 && renderTail.firstMiss.expectedSequence == 1);
    CaptureTimingTail captureTail;
    captureTail.append({});
    check("capture timing default-off retains no records", captureTail.total == 0 && captureTail.count() == 0);
    captureTail.enabled = true;
    for (uint32_t i = 0; i < 70; ++i)
        captureTail.append({CaptureTimingTail::Stage::getBuffer, i * 10, i * 10 + 3,
            largeSequence + i, largeSequence + 100 + i, 480, i, S_OK});
    check("capture timing wrap retains paired host and device timestamps without precision loss", captureTail.total == 70
        && captureTail.count() == 64 && captureTail.oldest(0).begin == 60
        && captureTail.oldest(0).deviceFrame == largeSequence + 6
        && captureTail.oldest(63).deviceQpc100ns == largeSequence + 169
        && captureTail.oldest(63).end == 693 && captureTail.oldest(63).flags == 69);
    auto recoveredTail = captureTail;
    recoveredTail.markRecovery(largeSequence + 70, largeSequence + 77, 7, 480, 1, true, true);
    for (uint32_t i = 70; i < 110; ++i)
        recoveredTail.append({CaptureTimingTail::Stage::getBuffer, i * 10, i * 10 + 3,
            largeSequence + i, largeSequence + 100 + i, 480, i, S_OK});
    const auto& window = recoveredTail.firstRecovery;
    check("first recovery preserves chronology while ordinary capture tail keeps rolling", window.present
        && window.precedingCount == 32 && window.count == 64
        && window.records[0].deviceFrame == largeSequence + 38
        && window.records[31].deviceFrame == largeSequence + 69
        && window.records[32].deviceFrame == largeSequence + 70
        && window.records[63].deviceFrame == largeSequence + 101
        && recoveredTail.total == 110 && recoveredTail.oldest(63).deviceFrame == largeSequence + 109);
    recoveredTail.markRecovery(0, 0, 0, 0, 0, false, false);
    check("later recovery cannot overwrite first packet metadata", window.expectedPosition == largeSequence + 70
        && window.devicePosition == largeSequence + 77 && window.missingFrames == 7
        && window.packetFrames == 480 && window.packetFlags == 1 && window.anchored && window.timestampValid);
    CaptureTimingTail earlyTail; earlyTail.enabled = true; earlyTail.append({});
    CaptureTimingTail waitTail; waitTail.enabled = true;
    waitTail.append({CaptureTimingTail::Stage::wait, 10, 20, 0, 0, 0, 0, WAIT_TIMEOUT, true});
    waitTail.markRecovery(480, 480, 0, 480, 1, true, true);
    waitTail.append({CaptureTimingTail::Stage::wait, 30, 40, 0, 0, 0, 0, WAIT_TIMEOUT, false});
    waitTail.markSourceStarvation(40, 50);
    check("event windows retain per-wait timer participation independently of equal timeout codes",
        waitTail.firstRecovery.records[0].serviceTimerArmed && !waitTail.firstRecovery.records[1].serviceTimerArmed
        && waitTail.firstRecovery.records[0].result == WAIT_TIMEOUT && waitTail.firstRecovery.records[1].result == WAIT_TIMEOUT
        && waitTail.firstSourceStarvation.records[0].serviceTimerArmed && !waitTail.firstSourceStarvation.records[1].serviceTimerArmed);
    earlyTail.markRecovery(0, 7, 7, 480, 1, true, true);
    for (uint32_t i = 0; i < 40; ++i) earlyTail.append({});
    check("early recovery retains exactly32 subsequent records despite partial preceding window",
        earlyTail.firstRecovery.precedingCount == 1 && earlyTail.firstRecovery.count == 33 && earlyTail.total == 41);
    CaptureTimingTail disabledTail; disabledTail.markRecovery(0, 7, 7, 480, 1, true, true);
    earlyTail = {}; earlyTail.enabled = true; earlyTail.markRecovery(0, 7, 7, 480, 1, true, true);
    earlyTail.append({}); earlyTail.frozen = true; earlyTail.append({});
    check("disabled or terminal capture cannot collect a misleading complete recovery window",
        !disabledTail.firstRecovery.present && earlyTail.firstRecovery.count == 1 && earlyTail.firstRecovery.precedingCount == 0);
    captureTail.frozen = true; captureTail.append({});
    check("capture failure tail remains frozen during cleanup", captureTail.total == 70
        && captureTail.oldest(63).frames == 480 && captureTail.oldest(63).stage == CaptureTimingTail::Stage::getBuffer);
    // These fixtures verify single-writer collectors, not physical WASAPI
    // callback execution or an event-local worker scheduling diagnosis.
    SourceStarvationObservation shortage;
    shortage.underruns = shortage.episodes = 1; shortage.insertedFrames = frames;
    shortage.availableInputFrames = 127.5; shortage.committedCorrectionPpm = -25.25;
    shortage.quantum = {12, largeSequence + 19, 768, 191, 193, 195, true, false};
    RenderTimingTail sourceTail;
    check("source event default-off retains no event or records", !sourceTail.markSourceStarvation(shortage)
        && !sourceTail.firstSourceStarvation.present && sourceTail.callbackTotal == 0 && sourceTail.quantumTotal == 0);
    sourceTail.enabled = true;
    check("source event requires positive host QPC frequency", !sourceTail.markSourceStarvation(shortage)
        && !sourceTail.firstSourceStarvation.present);
    sourceTail.frequency = 10000000;
    auto noShortage = shortage; noShortage.underruns = 0;
    check("clean source timing does not fabricate an event", !sourceTail.markSourceStarvation(noShortage)
        && !sourceTail.firstSourceStarvation.present && !sourceTail.firstSourceStarvation.qpcUnavailable);
    for (uint32_t i = 0; i < 12; ++i)
    {
        auto* callback = sourceTail.appendCallback(i * 20, i * 20 + 1, i * 20 + 2, 1056);
        if (i < 11) callback->releaseQpc = i * 20 + 19;
    }
    for (uint32_t i = 0; i < 20; ++i)
        sourceTail.appendQuantum({12, largeSequence + i, i % 5 * frames, i * 10 + 1, i * 10 + 3, i * 10 + 5, true, false});
    const bool firstSource = sourceTail.markSourceStarvation(shortage);
    auto& sourceWindow = sourceTail.firstSourceStarvation;
    check("first source event retains bounded render chronology through the event", firstSource && sourceWindow.present
        && sourceWindow.precedingCallbacks == 4 && sourceWindow.callbackCount == 4
        && sourceWindow.callbacks[0].callback == 9 && sourceWindow.callbacks[3].callback == 12
        && sourceWindow.precedingQuanta == 8 && sourceWindow.quantumCount == 8
        && sourceWindow.quanta[0].inputSequence == largeSequence + 12
        && sourceWindow.quanta[7].inputSequence == largeSequence + 19
        && sourceWindow.precedingCallbacksTruncated && sourceWindow.precedingQuantaTruncated && !sourceWindow.complete());
    auto& eventCallback = sourceTail.callbacks[(sourceTail.callbackTotal - 1) % sourceTail.callbackCapacity];
    eventCallback.releaseQpc = 249; sourceWindow.finishCallback(eventCallback);
    auto laterShortage = shortage; laterShortage.insertedFrames = 1024; laterShortage.quantum.endQpc = 999;
    check("source event retains first counter and exact uint64 sequence despite later episodes",
        !sourceTail.markSourceStarvation(laterShortage) && sourceWindow.observation.insertedFrames == frames
        && sourceWindow.observation.quantum.inputSequence == largeSequence + 19
        && sourceWindow.observation.availableInputFrames == 127.5
        && sourceWindow.observation.committedCorrectionPpm == -25.25 && sourceWindow.callbacks[3].releaseQpc == 249);
    for (uint32_t i = 0; i < 40; ++i)
    {
        auto* callback = sourceTail.appendCallback(300 + i * 20, 301 + i * 20, 302 + i * 20, 512);
        callback->releaseQpc = 319 + i * 20; sourceWindow.finishCallback(*callback);
        sourceTail.appendQuantum({callback->callback, largeSequence + 20 + i, 0, 303 + i * 20, 305 + i * 20, 307 + i * 20, true, false});
    }
    check("source following window completes at fixed counts while ordinary tails keep rolling", sourceWindow.complete()
        && sourceWindow.callbackCount == 8 && sourceWindow.quantumCount == 16
        && sourceWindow.callbacks[7].callback == 16 && sourceWindow.callbacks[7].releaseQpc == 379
        && sourceWindow.quanta[15].inputSequence == largeSequence + 27
        && sourceTail.callbackTotal == 52 && sourceTail.quantumTotal == 60);
    sourceTail.firstMiss = firstMiss; sourceTail.frozen = true; sourceTail.appendQuantum({});
    check("later deadline freeze preserves independent first source and first miss evidence", sourceWindow.complete()
        && sourceWindow.observation.quantum.endQpc == 195 && sourceTail.firstMiss.checkBeginQpc == firstMiss.checkBeginQpc
        && sourceTail.firstMiss.expectedSequence == 1 && sourceTail.quantumTotal == 60);
    RenderTimingTail partialSource; partialSource.enabled = true; partialSource.frequency = 10000000;
    auto* partialCallback = partialSource.appendCallback(1, 2, 3, 256);
    partialSource.appendQuantum(shortage.quantum); partialSource.markSourceStarvation(shortage);
    partialSource.firstMiss = firstMiss; partialSource.frozen = true;
    partialCallback->releaseQpc = 201; partialSource.firstSourceStarvation.finishCallback(*partialCallback);
    partialSource.appendQuantum({});
    check("faulting event callback finishes even when following render window is incomplete",
        !partialSource.firstSourceStarvation.complete() && partialSource.firstSourceStarvation.callbackCount == 1
        && partialSource.firstSourceStarvation.callbacks[0].releaseQpc == 201
        && partialSource.firstSourceStarvation.quantumCount == 1 && partialSource.firstMiss.present);
    RenderTimingTail failedQpc; failedQpc.enabled = true; failedQpc.frequency = 10000000;
    auto missingQpc = shortage; missingQpc.quantum.endQpc = 0;
    check("missing first-event QPC is explicit and cannot relabel a later shortage as first",
        !failedQpc.markSourceStarvation(missingQpc) && failedQpc.firstSourceStarvation.qpcUnavailable
        && !failedQpc.markSourceStarvation(shortage) && !failedQpc.firstSourceStarvation.present);
    CaptureTimingTail sourceCapture;
    sourceCapture.markSourceStarvation(195, 400);
    check("capture source window remains absent when disabled or unrequested", !sourceCapture.firstSourceStarvation.present
        && sourceCapture.total == 0);
    sourceCapture.enabled = true;
    for (uint32_t i = 0; i < 20; ++i)
        sourceCapture.append({CaptureTimingTail::Stage::publish, i * 10, i * 10 + 3, largeSequence + i, 0, 480, 0, S_OK});
    sourceCapture.markSourceStarvation(0, 400); sourceCapture.markSourceStarvation(195, 190);
    check("capture source observation rejects absent request or invalid host ordering", !sourceCapture.firstSourceStarvation.present);
    sourceCapture.markSourceStarvation(195, 400);
    sourceCapture.markRecovery(largeSequence + 20, largeSequence + 27, 7, 480, 1, true, true);
    auto& sourceCaptureWindow = sourceCapture.firstSourceStarvation;
    check("late capture observer retains its own tail and explicit detection lag", sourceCaptureWindow.present
        && sourceCaptureWindow.requestedQpc == 195 && sourceCaptureWindow.observedQpc == 400
        && sourceCaptureWindow.observedQpc - sourceCaptureWindow.requestedQpc == 205
        && sourceCaptureWindow.precedingCount == 16 && sourceCaptureWindow.count == 16
        && sourceCaptureWindow.precedingTruncated && sourceCaptureWindow.records[0].deviceFrame == largeSequence + 4
        && sourceCaptureWindow.records[15].deviceFrame == largeSequence + 19 && !sourceCaptureWindow.complete());
    for (uint32_t i = 20; i < 70; ++i)
        sourceCapture.append({CaptureTimingTail::Stage::publish, i * 10, i * 10 + 3, largeSequence + i, 0, 480, 0, S_OK});
    sourceCapture.markSourceStarvation(900, 1000);
    check("capture source window survives independent capture recovery and rolling tail", sourceCaptureWindow.complete()
        && sourceCaptureWindow.count == 32 && sourceCaptureWindow.records[31].deviceFrame == largeSequence + 35
        && sourceCaptureWindow.requestedQpc == 195 && sourceCaptureWindow.observedQpc == 400
        && sourceCapture.firstRecovery.present && sourceCapture.firstRecovery.precedingCount == 20
        && sourceCapture.firstRecovery.count == 52 && sourceCapture.firstRecovery.missingFrames == 7
        && sourceCapture.total == 70 && sourceCapture.oldest(63).deviceFrame == largeSequence + 69);
    CaptureTimingTail partialCapture; partialCapture.enabled = true;
    partialCapture.markSourceStarvation(195, 401); partialCapture.append({}); partialCapture.frozen = true;
    partialCapture.append({});
    CaptureTimingTail terminalCapture; terminalCapture.enabled = true; terminalCapture.frozen = true;
    terminalCapture.markSourceStarvation(195, 500);
    check("terminal capture exposes partial or unfulfilled source window without fabrication",
        partialCapture.firstSourceStarvation.present && !partialCapture.firstSourceStarvation.complete()
        && partialCapture.firstSourceStarvation.count == 1 && !terminalCapture.firstSourceStarvation.present);
    CaptureTimingTail earlySourceCapture; earlySourceCapture.enabled = true; earlySourceCapture.append({});
    earlySourceCapture.markSourceStarvation(195, 401);
    for (uint32_t i = 0; i < 40; ++i) earlySourceCapture.append({});
    check("early capture source event completes only following half despite short preceding tail",
        earlySourceCapture.firstSourceStarvation.complete() && earlySourceCapture.firstSourceStarvation.precedingCount == 1
        && earlySourceCapture.firstSourceStarvation.count == 17 && !earlySourceCapture.firstSourceStarvation.precedingTruncated);
    fresh = std::make_unique<Shared>(); fresh->ready = 1; fresh->ownerPid = GetCurrentProcessId();
    fresh->sampleRate = fresh->preparedSampleRate = 48000; fresh->historyKind = HistoryKind::finite;
    GraphHandoff graphTiming;
    bool graphTimed = graphTiming.prepare(*fresh, 7, 48000); graphTiming.enableTiming(true);
    for (uint32_t i = 0; i < 7; ++i) graphTimed &= graphTiming.process(in, out);
    graphTimed &= !graphTiming.process(in, out);
    check("graph wrapper preserves active first-miss identity and timing", graphTimed
        && graphTiming.firstDeadlineMiss().present && !graphTiming.firstDeadlineMiss().candidate
        && graphTiming.firstDeadlineMiss().expectedSequence == 1 && graphTiming.timingInputSequence() == 8);
#endif
    int failed=0; for (auto& r : results) failed += !r.pass;
    std::ofstream file(std::filesystem::path(argv[1]),std::ios::binary);
    file << "{\"count\":" << results.size() << ",\"failed\":" << failed << ",\"cases\":[";
    for(size_t i=0;i<results.size();++i) file << (i ? "," : "") << "{\"name\":\"" << results[i].name << "\",\"passed\":" << (results[i].pass ? "true" : "false") << '}';
    file << "]}";
    std::cout << results.size() << " checks, " << failed << " failed\n";
    return failed || !file ? 1 : 0;
}
