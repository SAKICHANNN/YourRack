#include "transport/ClockBridge.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

namespace
{
struct Result { std::string name; bool pass; double value, limit; };
std::vector<Result> results;
// Freeze the original rate matrix; new nominal rates are appended separately.
constexpr std::array<uint32_t,6> legacySampleRates{44100,48000,88200,96000,176400,192000};
void check(std::string name, bool pass, double value, double limit) { results.push_back({std::move(name),pass,value,limit}); }
struct Metrics { bool ok=true; double amplitude=0, phaseDegrees=0, dcError=0, minimumFill=1e30, maximumFill=-1e30; aura::ClockBridge::Diagnostics diagnostics {}; };
Metrics simulate(double inputRate, double outputRate, double seconds, double frequency, double driftPpm, bool correction, bool dc=false, double measuredFrequency=-1)
{
    aura::ClockBridge bridge; Metrics result;
    result.ok=bridge.prepare(inputRate,outputRate,4096,2048,correction);
    std::array<float,4096> il {},ir {},ol {},orr {};
    const float* in[] {il.data(),ir.data()}; float* out[] {ol.data(),orr.data()};
    uint64_t sourceIndex=0;
    auto push=[&](uint32_t count)
    {
        for(uint32_t n=0;n<count;++n)
        {
            const float v=dc ? .25f : (float)(.25*std::sin(2*std::numbers::pi*frequency*sourceIndex/inputRate));
            il[n]=v;ir[n]=-v;++sourceIndex;
        }
        if(!bridge.push(in,count))result.ok=false;
    };
    push(2048);
    constexpr std::array<uint32_t,8> blocks {1,127,509,64,1024,3,257,31};
    uint64_t outputIndex=0, produced=0, fitCount=0;
    const auto total=(uint64_t)std::llround(outputRate*seconds);
    double sine=0,cosine=0,dcError=0;
    size_t blockIndex=0;
    while(outputIndex<total && result.ok)
    {
        const auto count=(uint32_t)std::min<uint64_t>(blocks[blockIndex++%blocks.size()],total-outputIndex);
        const auto expected=(uint64_t)std::floor((outputIndex+count)*inputRate/outputRate*(1+driftPpm*1e-6));
        uint64_t needed=expected-produced;
        while(needed && result.ok){auto n=(uint32_t)std::min<uint64_t>(needed,4096);push(n);needed-=n;}
        produced=expected;
        if(!bridge.render(out,count)){result.ok=false;break;}
        for(uint32_t n=0;n<count;++n) if(!std::isfinite(ol[n])||!std::isfinite(orr[n])||std::abs(ol[n]+orr[n])>1e-7f)
            result.ok=false;
        const auto d=bridge.diagnostics(); result.minimumFill=std::min(result.minimumFill,d.bufferedInputFrames);result.maximumFill=std::max(result.maximumFill,d.bufferedInputFrames);
        if(seconds<=3) for(uint32_t n=0;n<count;++n) if(outputIndex+n >= (uint64_t)outputRate)
        {
            const double angle=2*std::numbers::pi*(measuredFrequency<0?frequency:measuredFrequency)*(outputIndex+n)/outputRate;
            sine+=ol[n]*std::sin(angle);cosine+=ol[n]*std::cos(angle);dcError=std::max(dcError,std::abs(ol[n]-.25));++fitCount;
        }
        outputIndex+=count;
    }
    result.diagnostics=bridge.diagnostics();result.dcError=dcError;
    if(fitCount){result.amplitude=2*std::hypot(sine,cosine)/fitCount;result.phaseDegrees=std::atan2(cosine,sine)*180/std::numbers::pi;}
    return result;
}
void impulseLatency()
{
    aura::ClockBridge bridge;bridge.prepare(48000,48000,4096,2048,false);
    float l=0,r=0,yl=0,yr=0;const float* in[]{&l,&r};float* out[]{&yl,&yr};
    int peakAt=-1,priming=0;float peak=0;bool healthy=true;
    // Output-clock tick precedes capture publication. This models startup from
    // empty FIFO and records actual silent priming ticks, not a nominal offset.
    for(int tick=0;tick<8192;++tick)
    {
        const bool got=bridge.render(out,1);
        if(!got){if(bridge.diagnostics().status==aura::ClockBridge::Status::priming)++priming;else healthy=false;}
        if(std::abs(yl)>peak){peak=std::abs(yl);peakAt=tick;}
        l=r=tick==0?1.0f:0.0f;if(!bridge.push(in,1))healthy=false;
    }
    auto d=bridge.diagnostics();
    check("measured startup impulse latency in output frames",healthy && peakAt==2048,peakAt,2048);
    check("startup silence is explicitly priming, not underrun",priming==2048 && d.underruns==0,priming,2048);
    check("impulse peak is finite and nonzero",std::isfinite(peak)&&peak>.5f,peak,.5);
}
void silentRetargetTests(bool trimStartupSilence)
{
    aura::ClockBridge bridge;
    constexpr uint32_t rate = 48000, original = 8192, shorter = 2048, quantum = 256;
    constexpr uint32_t difference = original - shorter;
    std::array<float, original> left{}, right{};
    std::array<float, quantum> outputLeft{}, outputRight{};
    const float* input[]{left.data(), right.data()};
    float* output[]{outputLeft.data(), outputRight.data()};
    aura::ClockBridge::SourceObservation observed;
    bool healthy = bridge.prepare(rate, rate, original, original, true, true,
        false, false, 0, false, trimStartupSilence, true);
    if (trimStartupSilence)
    {
        const bool refusesPriming = !bridge.requestSilentRetarget(shorter);
        healthy = healthy && bridge.pushCapturePacket(input, original, true)
            && bridge.pushCapturePacket(input, quantum, true) && bridge.render(output, quantum, &observed);
        const auto startup = bridge.diagnostics();
        check("exclusive-style startup trim still runs before live retarget is allowed",
            healthy && refusesPriming && startup.startupTrimmedInputFrames == quantum
                && startup.liveTargetFrames == original && startup.silentRetargetTrimmedInputFrames == 0,
            static_cast<double>(startup.startupTrimmedInputFrames), quantum);
    }
    const auto step = [&](bool clean = true)
    {
        const bool pushed = bridge.pushCapturePacket(input, quantum, clean);
        const bool rendered = bridge.render(output, quantum, &observed);
        healthy = healthy && pushed && rendered;
    };
    right.fill(.25f);
    healthy = healthy && bridge.push(input, trimStartupSilence ? quantum : original);
    for (int i = 0; i < 100; ++i) step();

    const bool admitted = bridge.requestSilentRetarget(shorter);
    const bool refusedSecond = !bridge.requestSilentRetarget(shorter + quantum);
    for (int i = 0; i < 36; ++i) step();
    check("silent retarget waits for both channels to be digital zero",
        healthy && admitted && refusedSecond && bridge.silentRetargetPending()
            && bridge.liveTargetFrames() == original && bridge.diagnostics().silentRetargetTrimmedInputFrames == 0
            && outputRight.back() > .2f,
        bridge.liveTargetFrames(), original);
    bridge.cancelSilentRetarget();
    check("waiting silent retarget cancels without moving the live target",
        !bridge.silentRetargetPending() && bridge.liveTargetFrames() == original
            && !bridge.requestSilentRetarget(original + quantum)
            && !bridge.requestSilentRetarget(shorter + 1),
        bridge.liveTargetFrames(), original);

    right.fill(0.f);
    const bool enqueued = bridge.requestSilentRetarget(shorter);
    step();
    step(false); // Digital zeros from a dirty native packet are not proof.
    const auto dirtyEnd = bridge.publishedInputFrames() + aura::ClockBridge::lookaheadFrames - 1;
    bool trimmedCleanWindow = false;
    for (int i = 0; healthy && bridge.silentRetargetPending() && i < 90; ++i)
    {
        step();
        if (observed.retargetTrimmedInputFrames)
            trimmedCleanWindow = observed.retargetTrimmedInputFrames == difference && observed.sourceBacked
                && observed.cursorBefore - difference - (aura::ClockBridge::lookaheadFrames - 1) >= dirtyEnd
                && observed.fractionBefore >= 0 && !observed.intentionalRetargetSilence && !observed.syntheticRecovery;
    }
    auto diagnostics = bridge.diagnostics();
    check("silent shortening preserves FIR support and immutable startup admission",
        healthy && enqueued && trimmedCleanWindow && !bridge.silentRetargetPending()
            && diagnostics.liveTargetFrames == shorter && diagnostics.targetFrames == original
            && diagnostics.recoveryBudgetOutputFrames == original
            && diagnostics.silentRetargetTrimmedInputFrames == difference
            && diagnostics.bufferedInputFrames < shorter + 2 * quantum,
        static_cast<double>(diagnostics.silentRetargetTrimmedInputFrames), difference);

    const bool restore = bridge.requestSilentRetarget(original);
    step();
    const auto heldCursor = observed.cursorBefore;
    const auto heldFraction = observed.fractionBefore;
    const bool beganRefill = observed.intentionalRetargetSilence && bridge.silentRetargetPending();
    bridge.cancelSilentRetarget(); // A committed refill completes at the old cursor.
    bool frozen = true;
    for (uint32_t i = 1; i + 1 < difference / quantum; ++i)
    {
        right[0] = i == 1 ? 1.f : 0.f; // A new onset arrives during the hold.
        step();
        frozen = frozen && observed.intentionalRetargetSilenceFrames == quantum
            && !observed.syntheticRecovery && !observed.sourceBacked
            && observed.cursorAfter == heldCursor && observed.fractionAfter == heldFraction
            && std::all_of(outputRight.begin(), outputRight.end(), [](float sample) { return sample == 0.f; });
    }
    const bool pushed = bridge.pushCapturePacket(input, quantum, true);
    const bool shortHold = bridge.render(output, quantum / 2, &observed)
        && observed.intentionalRetargetSilenceFrames == quantum / 2
        && observed.cursorAfter == heldCursor && bridge.silentRetargetPending();
    const bool straddled = bridge.render(output, quantum, &observed)
        && observed.intentionalRetargetSilenceFrames == quantum / 2 && !observed.syntheticRecovery
        && observed.cursorBefore == heldCursor && observed.cursorAfter > heldCursor
        && std::all_of(outputRight.begin(), outputRight.begin() + quantum / 2, [](float sample) { return sample == 0.f; });
    frozen = frozen && pushed && shortHold && straddled;
    diagnostics = bridge.diagnostics();
    check("committed refill holds the source cursor and emits only its exact zero-quanta budget",
        healthy && restore && beganRefill && frozen && !bridge.silentRetargetPending()
            && diagnostics.liveTargetFrames == original && diagnostics.silentRetargetInsertedOutputFrames == difference
            && diagnostics.startupTrimmedInputFrames == (trimStartupSilence ? quantum : 0)
            && diagnostics.insertedOutputFrames == 0 && diagnostics.recoveryEpisodes == 0
            && diagnostics.underruns == 0 && diagnostics.overflows == 0,
        static_cast<double>(diagnostics.silentRetargetInsertedOutputFrames), difference);

    right.fill(0.f);
    float peak = 0;
    for (int i = 0; healthy && i < 48; ++i)
    {
        step();
        for (const float sample : outputRight) peak = std::max(peak, std::abs(sample));
    }
    check("a real onset queued during intentional silence remains in programme",
        healthy && peak > .5f, peak, .5);
}

void crossRateSilentRetargetTest(uint32_t outputRate, const char* rates)
{
    constexpr uint32_t inputRate = 48000, quantum = 256;
    constexpr uint32_t original = 8192, shorter = 2048;
    constexpr uint32_t inputDelta = original - shorter;
    const auto expectedHold = (inputDelta * outputRate + inputRate / 2) / inputRate;
    aura::ClockBridge bridge;
    std::array<float, original> left{}, right{};
    std::array<float, quantum> outputLeft{}, outputRight{};
    const float* input[]{left.data(), right.data()};
    float* output[]{outputLeft.data(), outputRight.data()};
    aura::ClockBridge::SourceObservation observation;
    uint64_t renderedFrames = 0;
    right.fill(.25f);
    bool healthy = bridge.prepare(inputRate, outputRate, original, original, true, true,
        false, false, 0, false, true, true) && bridge.push(input, original);
    const auto step = [&]
    {
        const auto next = renderedFrames + quantum;
        const auto captured = uint32_t(next * inputRate / outputRate - renderedFrames * inputRate / outputRate);
        const bool pushed = bridge.pushCapturePacket(input, captured, true);
        const bool processed = bridge.render(output, quantum, &observation);
        healthy = healthy && pushed && processed;
        renderedFrames = next;
    };
    for (int n = 0; healthy && n < 100; ++n) step();
    const bool shortened = bridge.requestSilentRetarget(shorter);
    for (int n = 0; healthy && n < 16; ++n) step();
    const bool waitedForQuiet = bridge.silentRetargetPending() && bridge.liveTargetFrames() == original
        && bridge.diagnostics().silentRetargetTrimmedInputFrames == 0 && outputRight.back() > .2f;
    right.fill(0.f);
    for (int n = 0; healthy && bridge.silentRetargetPending() && n < 80; ++n) step();
    const auto cut = bridge.diagnostics();
    check(std::string(rates) + " shortening consumes only the requested silent input frames",
        healthy && shortened && waitedForQuiet && !bridge.silentRetargetPending()
            && cut.liveTargetFrames == shorter && cut.silentRetargetTrimmedInputFrames == inputDelta,
        double(cut.silentRetargetTrimmedInputFrames), inputDelta);

    // With no driver clock, refill just before the eight-second publication
    // estimate. Its stopped source cursor must not look like clock mismatch.
    while (healthy && renderedFrames + 4 * quantum < uint64_t(outputRate) * 8) step();
    const bool restored = bridge.requestSilentRetarget(original);
    uint64_t heldCursor = 0;
    double heldFraction = 0;
    uint32_t heldFrames = 0;
    bool intact = true, exactPartial = expectedHold % quantum == 0;
    for (int n = 0; healthy && bridge.silentRetargetPending() && n < 90; ++n)
    {
        right[0] = heldFrames == 3 * quantum ? 1.f : 0.f;
        step();
        const auto held = observation.intentionalRetargetSilenceFrames;
        if (!held) continue;
        if (!heldFrames)
        {
            heldCursor = observation.cursorBefore;
            heldFraction = observation.fractionBefore;
        }
        intact = intact && !observation.syntheticRecovery
            && observation.cursorBefore == heldCursor && observation.fractionBefore == heldFraction
            && std::all_of(outputRight.begin(), outputRight.begin() + held, [](float v) { return v == 0.f; });
        if (held == quantum)
            intact = intact && observation.cursorAfter == heldCursor && observation.fractionAfter == heldFraction;
        else
            exactPartial = held == expectedHold % quantum && observation.cursorAfter > heldCursor;
        heldFrames += held;
    }
    const auto refilled = bridge.diagnostics();
    check(std::string(rates) + " refill holds the cursor for the converted number of output frames",
        healthy && restored && intact && exactPartial && heldFrames == expectedHold && !bridge.silentRetargetPending()
            && refilled.liveTargetFrames == original && refilled.silentRetargetInsertedOutputFrames == expectedHold
            && refilled.silentRetargetTrimmedInputFrames == inputDelta && refilled.insertedOutputFrames == 0,
        heldFrames, expectedHold);

    right.fill(0.f);
    float peak = 0.f;
    for (int n = 0; healthy && n < 50; ++n)
    {
        step();
        for (float sample : outputRight) peak = std::max(peak, std::abs(sample));
    }
    const auto final = bridge.diagnostics();
    check(std::string(rates) + " refill does not contaminate the fallback rate estimate",
        healthy && final.clockRatePath == 3 && std::abs(final.correctionPpm) < 1.,
        final.correctionPpm, 1.);
    check(std::string(rates) + " preserves an onset that arrives during the refill",
        healthy && peak > .5f && final.underruns == 0 && final.overflows == 0 && final.recoveryEpisodes == 0, peak, .5);
}

void faultTests()
{
    aura::ClockBridge bridge;bridge.prepare(48000,48000,4096,2048,false);
    std::array<float,4096> l{},r{},o{},p{};const float* in[]{l.data(),r.data()};float* out[]{o.data(),p.data()};
    bridge.push(in,2048);bool began=bridge.render(out,256);
    bool faulted=false;for(int n=0;n<20;++n)if(!bridge.render(out,256)){faulted=true;break;}
    auto d=bridge.diagnostics();check("running underrun latches explicit fault",began&&faulted&&d.status==aura::ClockBridge::Status::underrun&&d.underruns==1,static_cast<double>(d.underruns),1);
    check("latched underrun rejects producer restart",!bridge.push(in,256),bridge.push(in,0)?1:0,0);
    bridge.prepare(48000,48000,4096,2048,false);
    while(bridge.push(in,4096)){}
    d=bridge.diagnostics();check("overflow latches explicit fault",d.status==aura::ClockBridge::Status::overflow&&d.overflows==1,static_cast<double>(d.overflows),1);
}
void capacityRejectionTests()
{
    using Clock = aura::ClockBridge;
    Clock bridge;
    std::array<float,4096> inputL{}, inputR{};
    std::array<float,256> outputL{}, outputR{};
    const float* input[]{inputL.data(),inputR.data()};
    float* output[]{outputL.data(),outputR.data()};
    bool ok = !bridge.capacityRejection().present && bridge.prepare(48000,48000,4096,2048,false)
        && bridge.push(input,4096) && bridge.render(output,256);
    check("accepted producer and source-backed render do not fabricate capacity rejection",
        ok && !bridge.capacityRejection().present,ok?1:0,1);
    for (int n=0;n<3;++n) ok = bridge.push(input,4096) && ok;
    const bool rejected = !bridge.push(input,480);
    const auto first = bridge.capacityRejection();
    check("running capacity rejection retains exact acquired tail history and nonzero free space",
        ok && rejected && first.present && first.statusBefore==Clock::Status::running
        && first.capacityFrames==16384 && first.writeHead==16511 && first.acquiredTail==256
        && first.usedFrames==16255 && first.freeFrames==129 && first.incomingFrames==480
        && first.pushedFramesBefore==16384 && bridge.diagnostics().pushedFrames==16384
        && bridge.diagnostics().status==Clock::Status::overflow && bridge.diagnostics().overflows==1,
        double(first.freeFrames),129);
    const bool stillRejected = !bridge.push(input,1) && !bridge.push(input,0);
    const auto retained = bridge.capacityRejection();
    check("first capacity rejection stays exact across later latched-fault calls",
        stillRejected && retained.present==first.present && retained.statusBefore==first.statusBefore
        && retained.capacityFrames==first.capacityFrames && retained.writeHead==first.writeHead
        && retained.acquiredTail==first.acquiredTail && retained.usedFrames==first.usedFrames
        && retained.freeFrames==first.freeFrames && retained.incomingFrames==first.incomingFrames
        && retained.pushedFramesBefore==first.pushedFramesBefore && bridge.diagnostics().overflows==1,
        double(retained.incomingFrames),480);
    ok = bridge.prepare(48000,48000,4096,2048,false);
    const auto cleared = bridge.capacityRejection();
    check("stopped reprepare clears the complete first capacity rejection",
        ok && !cleared.present && cleared.statusBefore==Clock::Status::unprepared
        && cleared.capacityFrames==0 && cleared.writeHead==0 && cleared.acquiredTail==0
        && cleared.usedFrames==0 && cleared.freeFrames==0 && cleared.incomingFrames==0
        && cleared.pushedFramesBefore==0,cleared.present?1:0,0);
    ok = !bridge.push(nullptr,1) && bridge.diagnostics().status==Clock::Status::invalidCall;
    check("invalid-call rejection does not fabricate a capacity decision",
        ok && !bridge.capacityRejection().present,ok?1:0,1);
    ok = bridge.prepare(48000,48000,4096,2048,false);
    inputL[0]=std::numeric_limits<float>::quiet_NaN();
    ok = !bridge.push(input,1) && ok;
    check("nonfinite payload rejection does not fabricate a capacity decision",
        ok && bridge.diagnostics().status==Clock::Status::invalidCall && !bridge.capacityRejection().present,
        ok?1:0,1);
    inputL[0]=0;
    ok = bridge.prepare(48000,48000,4096,2048,false);
    for (int n=0;n<3;++n) ok = bridge.push(input,4096) && ok;
    const bool primingRejected = !bridge.push(input,4096);
    const auto priming = bridge.capacityRejection();
    check("priming capacity rejection retains the initial zero-history allocation",
        ok && primingRejected && priming.present && priming.statusBefore==Clock::Status::priming
        && priming.capacityFrames==16384 && priming.writeHead==12415 && priming.acquiredTail==0
        && priming.usedFrames==12415 && priming.freeFrames==3969 && priming.incomingFrames==4096
        && priming.pushedFramesBefore==12288,double(priming.freeFrames),3969);
    const bool refused = !bridge.prepare(12345,48000,4096,2048,false);
    check("refused stopped preparation cannot retain a previous capacity decision",
        refused && !bridge.capacityRejection().present && bridge.diagnostics().status==Clock::Status::unprepared,
        bridge.capacityRejection().present?1:0,0);
}
void startupSilenceTrimTests()
{
    constexpr uint32_t target = 8192, block = 256, filter = 128;
    const auto trial = [&](uint32_t packetHead, uint32_t signalAt, float impulse, uint32_t expectedTrim)
    {
        aura::ClockBridge candidate, reference;
        std::array<float,9120> left{}, right{};
        std::array<float,block> actualL{}, actualR{}, expectedL{}, expectedR{};
        right[signalAt] = impulse;
        left[2400] = -.1f;
        const float* input[] {left.data(), right.data()};
        const float* shortened[] {left.data() + expectedTrim, right.data() + expectedTrim};
        float* actual[] {actualL.data(), actualR.data()};
        float* expected[] {expectedL.data(), expectedR.data()};
        const float* tail[] {left.data() + 8160, right.data() + 8160};
        bool valid = candidate.prepare(48000,44100,9120,target,false,false,false,false,0,false,true)
            && reference.prepare(48000,44100,9120,target,false)
            && candidate.push(input,8160) && !candidate.render(actual,block)
            && candidate.diagnostics().startupTrimmedInputFrames == 0
            && candidate.push(tail,packetHead - 8160) && reference.push(shortened,packetHead - expectedTrim);
        aura::ClockBridge::SourceObservation first;
        for (int k = 0; valid && k < 12; ++k)
            valid = candidate.render(actual,block,k == 0 ? &first : nullptr) && reference.render(expected,block)
                && actualL == expectedL && actualR == expectedR;
        const auto last = candidate.diagnostics();
        return valid && first.cursorBefore == filter - 1 + expectedTrim && first.acquiredHead == filter - 1 + packetHead
            && last.startupTrimmedInputFrames == expectedTrim && last.startupInitialInputFrames == packetHead - expectedTrim
            && last.pushedFrames == packetHead && last.underruns == 0 && last.insertedOutputFrames == 0;
    };
    check("two shared capture startup packet phases converge to one input queue without crossing the nominal SRC grid",
        trial(8640,1200,.125f,320) && trial(9120,1200,.125f,800), 0, 0);
    check("startup resampler keeps an onset too close for a full phase-aligned step",
        trial(9120,0,.125f,0) && trial(9120,287,.125f,0), 0, 0);
    check("startup resampler trims only the phase-aligned silence before an early cue and its FIR guard",
        trial(9120,288,.125f,160) && trial(9120,913,.125f,640)
        && trial(9120,927,.125f,640) && trial(9120,928,.125f,800), 0, 0);
    check("startup resampler does not trim a one-channel subnormal",
        trial(9120,100,std::numeric_limits<float>::denorm_min(),0), 0, 0);
}
void boundedRecoveryTests()
{
    for (const auto rates : {std::pair{48000,48000}, std::pair{96000,44100}, std::pair{44100,192000}})
    {
        aura::ClockBridge live, reference;
        std::array<float,4096> l{}, r{};
        std::array<float,256> actualL{}, actualR{}, expectedL{}, expectedR{};
        for (size_t n=0;n<l.size();++n) { l[n]=float(.1*std::sin(double(n)*.017)); r[n]=float(.07*std::cos(double(n)*.031)); }
        const float* source[]{l.data(),r.data()}; float* actual[]{actualL.data(),actualR.data()}; float* expected[]{expectedL.data(),expectedR.data()};
        bool healthy=live.prepare(rates.first,rates.second,4096,2048,false,true)
            && reference.prepare(rates.first,rates.second,4096,2048,false);
        healthy &= !live.render(actual,256) && live.diagnostics().insertedOutputFrames==0;
        healthy &= live.push(source,2048) && reference.push(source,4096);
        bool held=false, preserved=true;
        for(int n=0;n<100 && !held;++n)
        {
            const auto prior=live.diagnostics(); healthy &= live.render(actual,256);
            const auto now=live.diagnostics(); held=now.insertedOutputFrames!=prior.insertedOutputFrames;
            if (!held)
            {
                healthy &= reference.render(expected,256);
                for(size_t i=0;i<256;++i) preserved &= actualL[i]==expectedL[i] && actualR[i]==expectedR[i];
            }
            else preserved &= now.renderedFrames==prior.renderedFrames && now.correctionPpm==prior.correctionPpm;
        }
        const auto first=live.diagnostics();
        const float* rest[]{l.data()+2048,r.data()+2048};
        healthy &= held && live.push(rest,2048) && live.render(actual,256) && reference.render(expected,256);
        // A second independent SRC with the same full source provides the exact
        // phase/history oracle. Only the explicitly declared first64 fade differs.
        for(size_t i=0;i<256;++i)
        {
            const float gain=i<64 ? float(i+1)/64.0f : 1.0f;
            preserved &= actualL[i]==expectedL[i]*gain && actualR[i]==expectedR[i]*gain;
        }
        const auto resumed=live.diagnostics();
        bool faulted=false;
        for(int n=0;n<200 && !faulted;++n) faulted=!live.render(actual,256);
        const auto final=live.diagnostics();
        const auto label="bounded recovery "+std::to_string(rates.first)+"->"+std::to_string(rates.second);
        check(label+" exact retained source phase and declared fade",healthy&&preserved&&first.recoveryActive
            &&first.recoveryEpisodes==1&&!resumed.recoveryActive,healthy&&preserved?1:0,1);
        check(label+" lifetime insertion budget survives resume and exhausts",faulted
            &&final.status==aura::ClockBridge::Status::underrun&&final.recoveryEpisodes==2
            &&final.insertedOutputFrames==uint64_t(final.recoveryBudgetOutputFrames/256)*256
            &&final.recoveryBudgetOutputFrames-final.insertedOutputFrames<256,
            double(final.insertedOutputFrames),double(final.recoveryBudgetOutputFrames));
        check(label+" terminal budget fault cannot accept new source",!live.push(source,256),double(live.diagnostics().pushedFrames),4096);
    }
    aura::ClockBridge bridge;
    std::array<float,2048> l{},r{},outL{},outR{};
    const float* in[]{l.data(),r.data()};float* out[]{outL.data(),outR.data()};
    bool ok=bridge.prepare(48000,48000,4096,2048,true,true)&&bridge.push(in,2048);
    for(int n=0;n<16 && !bridge.diagnostics().recoveryActive;++n) ok &= bridge.render(out,256);
    const auto before=bridge.diagnostics();
    ok &= bridge.render(out,256);
    const auto after=bridge.diagnostics();
    check("successive shortage quanta each charged and controller frozen",ok&&before.recoveryActive
        &&after.insertedOutputFrames==before.insertedOutputFrames+256&&after.recoveryEpisodes==1
        &&after.correctionPpm==before.correctionPpm,double(after.insertedOutputFrames-before.insertedOutputFrames),256);
    l[0]=std::numeric_limits<float>::quiet_NaN();
    ok &= !bridge.push(in,1)&&!bridge.render(out,256);
    check("recovery never masks invalid producer fault",ok&&bridge.diagnostics().status==aura::ClockBridge::Status::invalidCall
        &&bridge.diagnostics().insertedOutputFrames==after.insertedOutputFrames,ok?1:0,1);
}
void idleRecoveryTests()
{
    aura::ClockBridge live, reference;
    std::array<float,2048> zeros{}, programme{};
    std::array<float,256> actualL{}, actualR{}, expectedL{}, expectedR{};
    programme.fill(.125f);
    const float* silence[]{zeros.data(), zeros.data()};
    const float* signal[]{programme.data(), programme.data()};
    float* actual[]{actualL.data(), actualR.data()};
    float* expected[]{expectedL.data(), expectedR.data()};
    bool healthy = live.prepare(48000,48000,4096,2048,false,true,false,false,0,true)
        && reference.prepare(48000,48000,4096,2048,false)
        && live.push(silence,2048) && reference.push(silence,2048);
    for (int block=0; block<100; ++block)
        healthy &= live.render(actual,256) && reference.render(expected,256)
            && live.push(silence,256) && reference.push(silence,256);
    for (int block=0; block<12 && !live.diagnostics().recoveryActive; ++block)
    {
        healthy &= live.render(actual,256);
        if (!live.diagnostics().recoveryActive) healthy &= reference.render(expected,256);
    }
    healthy &= live.diagnostics().recoveryActive;
    for (int block=0; block<12; ++block) healthy &= live.render(actual,256);
    const auto idle = live.diagnostics();
    healthy &= live.push(signal,2048) && reference.push(signal,2048)
        && live.render(actual,256) && reference.render(expected,256);
    check("idle recovery holds the source cursor and resumes without an input fade", healthy
        && idle.insertedOutputFrames == idle.idleInsertedOutputFrames && idle.idleInsertedOutputFrames > idle.recoveryBudgetOutputFrames
        && actualL == expectedL && actualR == expectedR, double(idle.idleInsertedOutputFrames), 3328);
    for (int block=0; block<20 && !live.diagnostics().recoveryActive; ++block) healthy &= live.render(actual,256);
    const auto audible = live.diagnostics();
    check("returning audio keeps the ordinary underrun limit and accounting", healthy && audible.recoveryActive
        && audible.idleInsertedOutputFrames == idle.idleInsertedOutputFrames
        && audible.insertedOutputFrames == audible.idleInsertedOutputFrames + 256,
        double(audible.insertedOutputFrames - audible.idleInsertedOutputFrames), 256);

    aura::ClockBridge exhausted;
    healthy = exhausted.prepare(48000,48000,4096,2048,false,true,false,false,0,true) && exhausted.push(silence,2048);
    for (int block=0; block<100; ++block) healthy &= exhausted.render(actual,256) && exhausted.push(silence,256);
    for (int block=0; block<80 && exhausted.render(actual,256); ++block) {}
    const auto total = exhausted.diagnostics();
    check("an uninterrupted silence outage keeps a finite recovery budget", healthy && total.status == aura::ClockBridge::Status::underrun
        && total.idleInsertedOutputFrames == 12000 / 256 * 256
        && total.insertedOutputFrames - total.idleInsertedOutputFrames == total.recoveryBudgetOutputFrames,
        double(total.insertedOutputFrames), 13824);
}
void idleQueueTrimTests()
{
    for (const auto rates : {std::pair{48000u,48000u}, std::pair{48000u,44100u}, std::pair{44100u,48000u}})
    for (const auto onset : {7850u, 0u, 64u})
    {
        const bool partial = onset == 64u;
        aura::ClockBridge live, reference;
        std::array<float,7900> zeros{}, right{};
        right[onset] = 0.125f;
        const float* silence[]{zeros.data(),zeros.data()};
        const float* backlog[]{zeros.data(),right.data()};
        const auto feedFrames = uint32_t(std::lround(256.0 * rates.first / rates.second));
        constexpr uint32_t syntheticFrames = 3328;
        auto expectedTrim = onset == 0 ? 0u : syntheticFrames * rates.first / rates.second;
        std::array<float,256> actualL{}, actualR{}, expectedL{}, expectedR{};
        float* actual[]{actualL.data(),actualR.data()};
        float* expected[]{expectedL.data(),expectedR.data()};
        bool healthy = live.prepare(rates.first,rates.second,8192,2048,false,true,false,false,0,true)
            && reference.prepare(rates.first,rates.second,8192,2048,false)
            && live.push(silence,2048) && reference.push(silence,2048);
        for (int block=0; block<100; ++block)
            healthy &= live.render(actual,256) && reference.render(expected,256)
                && live.push(silence,feedFrames) && reference.push(silence,feedFrames);
        int tailBlocks = 0;
        for (int block=0; block<12 && !live.diagnostics().recoveryActive; ++block)
        {
            healthy &= live.render(actual,256);
            if (!live.diagnostics().recoveryActive)
            { healthy &= reference.render(expected,256); ++tailBlocks; }
        }
        aura::ClockBridge::SourceObservation gap;
        for (int block=0; block<12; ++block) healthy &= live.render(actual,256,&gap);
        if (onset < 7850u)
        {
            const auto guard = gap.cursorAfter + uint32_t(live.diagnostics().filterLookaheadInputFrames) + 1;
            const auto impulse = gap.acquiredHead + onset;
            expectedTrim = uint32_t(impulse > guard ? impulse - guard : 0);
            healthy &= gap.syntheticRecovery && expectedTrim > 0 && expectedTrim < feedFrames;
            // Build a reference with the preceding zero span shortened in
            // source frames. Output callbacks retain their original SRC phase.
            healthy &= reference.prepare(rates.first,rates.second,8192,2048,false) && reference.push(silence,2048);
            for (int block=0; block<100; ++block)
                healthy &= reference.render(expected,256)
                    && reference.push(silence,block == 99 ? feedFrames - expectedTrim : feedFrames);
            healthy &= reference.push(backlog,uint32_t(zeros.size()));
            for (int block=0; block<tailBlocks; ++block) healthy &= reference.render(expected,256);
        }
        // The reference receives a pre-trimmed source timeline and follows the
        // same fractional resampling phase. Its audible samples must match.
        else
        {
            const float* trimmedBacklog[]{zeros.data()+expectedTrim,right.data()+expectedTrim};
            healthy &= reference.push(trimmedBacklog,uint32_t(zeros.size())-expectedTrim);
        }
        healthy &= live.push(backlog,uint32_t(zeros.size()));
        bool matched = true, signalHeard = false;
        for (int block=0; block<40; ++block)
        {
            healthy &= live.render(actual,256) && reference.render(expected,256);
            matched &= actualL == expectedL && actualR == expectedR;
            signalHeard |= std::any_of(actualR.begin(), actualR.end(), [](float value) { return value != 0.0f; });
            healthy &= live.push(silence,feedFrames) && reference.push(silence,feedFrames);
        }
        const auto result = live.diagnostics();
        const auto label = std::string(partial ? "trim leading silence before a nearby onset with exact PCM preservation"
            : onset == 0 ? "trim only prior digital silence before the first newly received frame" : "idle trim preserves the following impulse")
            + " at " + std::to_string(rates.first) + "->" + std::to_string(rates.second);
        check(label, healthy && matched && signalHeard && result.idleInsertedOutputFrames == syntheticFrames
                && result.idleTrimmedInputFrames == expectedTrim, double(result.idleTrimmedInputFrames), expectedTrim);
    }
}
void repeatedIdleRecoveryTests()
{
    enum class Programme { clean, early, earlyRepaired, repaired, brief };
    for (const auto programme : {Programme::clean, Programme::early, Programme::earlyRepaired, Programme::repaired, Programme::brief})
    {
        const bool early = programme == Programme::early || programme == Programme::earlyRepaired;
        constexpr uint32_t inputRate = 44100, outputRate = 48000;
        constexpr uint32_t quantum = 256, feed = 235, prefill = 2048, insertedPerGap = 33 * quantum;
        aura::ClockBridge bridge;
        std::array<float,12000> zeros{}, audio{};
        std::array<float,quantum> left{}, right{};
        audio.fill(.125f);
        const float* silence[]{zeros.data(), zeros.data()};
        const float* signal[]{audio.data(), audio.data()};
        float* output[]{left.data(), right.data()};
        bool healthy = bridge.prepare(inputRate, outputRate, uint32_t(zeros.size()), prefill, false,
            true, false, false, 0, true) && bridge.push(silence, prefill);
        const auto feedStream = [&](const float* const data[2], int blocks) {
            for (int i = 0; i < blocks && healthy; ++i)
                healthy = bridge.render(output, quantum) && bridge.push(data, feed);
        };
        const auto playGap = [&](uint32_t maxQuanta) {
            for (int i = 0; i < 80 && healthy && !bridge.diagnostics().recoveryActive; ++i)
                healthy = bridge.render(output, quantum);
            healthy &= bridge.diagnostics().recoveryActive;
            for (uint32_t i = 1; i < maxQuanta && healthy; ++i)
                healthy = bridge.render(output, quantum);
        };
        feedStream(silence, 110);
        playGap(33);
        const auto first = bridge.diagnostics();
        healthy &= first.idleInsertedOutputFrames == insertedPerGap && first.insertedOutputFrames == insertedPerGap;
        healthy &= early ? bridge.push(signal, prefill) : bridge.push(silence, 10300);
        feedStream(silence, early ? 1 : 45);
        const auto paid = bridge.diagnostics();
        const uint64_t expectedFirstTrim = early ? 0 : insertedPerGap * inputRate / outputRate;
        healthy &= paid.idleTrimmedInputFrames == expectedFirstTrim;
        if (programme == Programme::repaired) healthy &= bridge.pushCapturePacket(signal, feed, false);
        feedStream(signal, programme == Programme::brief ? 12 : 140);
        healthy &= bridge.diagnostics().idleTrimmedInputFrames == expectedFirstTrim;
        if (programme == Programme::earlyRepaired) healthy &= bridge.pushCapturePacket(silence, feed, false);
        if (early) healthy &= bridge.push(silence, 8500);
        feedStream(silence, early ? 145 : 113);
        if (early)
        {
            const auto deferredTrim = bridge.diagnostics().idleTrimmedInputFrames;
            const auto expected = programme == Programme::early ? insertedPerGap * inputRate / outputRate : 0;
            check(programme == Programme::early ? "later clean silence pays the outstanding recovery offset"
                : "unclean source revokes the outstanding recovery offset", healthy && deferredTrim == expected, double(deferredTrim), expected);
        }
        const bool renews = programme == Programme::clean;
        playGap(renews ? 33 : (12000 - insertedPerGap) / quantum + 1);
        const auto second = bridge.diagnostics();
        const auto expectedIdle = renews ? insertedPerGap * 2 : 12000 / quantum * quantum;
        if (renews)
        {
            healthy &= bridge.push(silence, 10300);
            feedStream(silence, 45);
        }
        const auto result = bridge.diagnostics();
        const auto expectedTrim = uint64_t(expectedIdle) * inputRate / outputRate;
        const auto label = renews ? "clean resumption renews the idle cap and retains sub-frame credit"
            : early ? "an early onset never renews the idle cap"
            : programme == Programme::repaired ? "an unclean source packet prevents idle cap renewal"
            : "brief audio cannot renew the idle cap";
        check(label, healthy && result.idleInsertedOutputFrames == expectedIdle
                && second.insertedOutputFrames == expectedIdle + (renews ? 0 : quantum)
                && (!renews || result.idleTrimmedInputFrames == expectedTrim),
            double(renews ? result.idleTrimmedInputFrames : result.idleInsertedOutputFrames),
            double(renews ? expectedTrim : expectedIdle));
    }
}
// Fixed startup schedules from the independent v175 comparison. The limits below
// guard against reintroducing integrator windup; they are not audible-quality limits.
void startupSlewTests()
{
    for (const uint32_t packet : {256u,1056u})
    {
        aura::ClockBridge bridge;
        bool ok = bridge.prepare(48000,48000,4096,1024,true,false);
        std::array<float,4096> source{}, left{}, right{};
        const float* in[]{source.data(),source.data()}; float* out[]{left.data(),right.data()};
        source.fill(.125f);
        ok = bridge.push(in,2112) && ok;
        uint64_t published = 0;
        double minimum = 0, maximum = 0, maximumSlew = 0, previous = 0;
        for (uint64_t output = 0; ok && output < 48000 * 120ull; output += 256)
        {
            const auto wanted = ((output + 256) / packet) * packet;
            while (published < wanted && ok)
            { ok = bridge.push(in,packet) && ok; published += packet; }
            ok = bridge.render(out,256) && ok;
            for (uint32_t n = 0; n < 256; ++n)
                ok = ok && std::isfinite(left[n]) && left[n] == right[n];
            const auto ppm = bridge.diagnostics().correctionPpm;
            minimum = std::min(minimum,ppm); maximum = std::max(maximum,ppm);
            maximumSlew = std::max(maximumSlew,std::abs(ppm-previous)*48000/256); previous = ppm;
        }
        const auto d = bridge.diagnostics();
        const std::string label = "excess startup / packet " + std::to_string(packet);
        check(label+" full finite stream without FIFO faults",ok && d.underruns==0 && d.overflows==0
            && d.renderedFrames==48000*120ull,static_cast<double>(d.renderedFrames),48000*120);
        const double overshootLimit = packet==256 ? 75 : 150;
        check(label+" later reverse overshoot remains bounded",minimum > -overshootLimit,minimum,-overshootLimit);
        check(label+" correction stays within original amplitude bound",minimum >= -500 && maximum <= 500,maximum,500);
        check(label+" correction keeps original slew bound",maximumSlew <= 50+1e-8,maximumSlew,50);
    }
}
void rateAndSupportTests(bool highRateOnly = false)
{
    const auto ratePair = [](uint32_t input, uint32_t output)
    {
        aura::ClockBridge bridge;
        const bool largest = uint64_t(input)*44100 > uint64_t(output)*192000;
        const bool larger = uint64_t(input)*44100 > uint64_t(output)*96000;
        const int expectedLookahead = largest ? 512 : larger ? 256 : 128;
        const auto minimumTarget = uint32_t(4*expectedLookahead);
        const std::string label=std::to_string(input)+"->"+std::to_string(output);
        const bool rejected = !bridge.prepare(input,output,4096,minimumTarget-1,false);
        const bool accepted = bridge.prepare(input,output,4096,minimumTarget,false);
        const auto d=bridge.diagnostics();
        check(label+" exact rate and minimum target",rejected&&accepted&&d.targetFrames==minimumTarget,d.targetFrames,minimumTarget);
        check(label+" actual lookahead",accepted&&d.filterLookaheadInputFrames==expectedLookahead
            &&aura::ClockBridge::filterLookaheadForRates(input,output)==expectedLookahead,d.filterLookaheadInputFrames,expectedLookahead);
        check(label+" bounded FIFO capacity",accepted&&d.capacityFrames>=4*minimumTarget+4096+4*uint32_t(expectedLookahead)
            &&d.capacityFrames<=1048576,d.capacityFrames,1048576);
    };
    if (!highRateOnly)
        for (const auto input : legacySampleRates) for (const auto output : legacySampleRates) ratePair(input,output);
    // Append all 28 newly admitted directed pairs, including both diagonals.
    for (const auto input : aura::audioSampleRates) for (const auto output : aura::audioSampleRates)
        if (input > 192000 || output > 192000) ratePair(input,output);
    for (double invalid : {0.0,44099.0,44100.5,88200.5,192000.5,352800.5,384000.5,384001.0,
            std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()})
    {
        aura::ClockBridge bridge;
        check("unsupported/fractional/nonfinite rate rejects",!bridge.prepare(invalid,48000)&&!bridge.prepare(48000,invalid)
            &&aura::ClockBridge::filterLookaheadForRates(invalid,48000)==0,0,0);
    }
    aura::ClockBridge bridge;
    check("new extreme input cap remains bounded",!bridge.prepare(384000,44100,65537,2048,false),0,0);
    check("new extreme target cap remains bounded",!bridge.prepare(384000,44100,4096,131073,false),0,0);
    constexpr std::array<std::pair<uint32_t,uint32_t>,6> highTracking{{
        {352800,352800},{384000,384000},{352800,44100},{384000,44100},
        {44100,384000},{48000,352800}}};
    for (const auto [inputRate, outputRate] : highTracking)
    {
        const auto minimum = aura::ClockBridge::minimumTrackingTarget(inputRate,outputRate);
        const auto quantumInput = uint32_t(std::ceil(256.0*inputRate/outputRate));
        const std::string label=std::to_string(inputRate)+"->"+std::to_string(outputRate)+" new tracking target";
        const bool refused = !bridge.prepare(inputRate,outputRate,8192,minimum-1);
        const bool prepared = bridge.prepare(inputRate,outputRate,8192,minimum);
        check(label+" exact operating-inventory boundary",minimum>0 && refused && prepared,minimum,minimum);
        std::array<float,8192> input{};
        std::array<float,256> left{},right{};
        const float* in[]{input.data(),input.data()}; float* out[]{left.data(),right.data()};
        aura::ClockBridge::SourceObservation observation;
        const bool priming = !bridge.render(out,256,&observation);
        check(label+" empty priming preserves source cursor",prepared && priming && observation.called
            && !observation.callSucceeded && !observation.sourceBacked
            && observation.statusAfter==aura::ClockBridge::Status::priming
            && observation.cursorBefore==observation.cursorAfter
            && observation.fractionBefore==observation.fractionAfter,0,0);
        const bool healthy = prepared && minimum+quantumInput<=input.size()
            && bridge.push(in,minimum+quantumInput) && bridge.render(out,256,&observation);
        const auto d=bridge.diagnostics();
        const double advance=double(observation.cursorAfter-observation.cursorBefore)
            +observation.fractionAfter-observation.fractionBefore;
        const double expected=256.0*inputRate/outputRate;
        check(label+" real first quantum has zero nominal correction",healthy && observation.sourceBacked
            && observation.callSucceeded && d.clockRatePath==3 && d.correctionPpm==0
            && d.underruns==0 && d.overflows==0 && std::abs(advance-expected)<1e-8,
            std::abs(advance-expected),1e-8);
    }
    {
        std::array<float,2048> input{};
        std::array<float,256> left{},right{};
        const float* in[]{input.data(),input.data()}; float* out[]{left.data(),right.data()};
        const bool prepared=bridge.prepare(384000,44100,2048,2048,false) && bridge.push(in,2048);
        left.fill(1);right.fill(-1);
        aura::ClockBridge::SourceObservation observation;
        const bool rendered=bridge.render(out,256,&observation);
        const auto d=bridge.diagnostics();
        check("384000->44100 whole-block shortage does not advance source",prepared && !rendered
            && d.status==aura::ClockBridge::Status::underrun && d.underruns==1 && d.renderedFrames==0
            && observation.cursorBefore==observation.cursorAfter
            && observation.fractionBefore==observation.fractionAfter,0,0);
        check("384000->44100 shortage clears both complete output planes",
            std::all_of(left.begin(),left.end(),[](float v){return v==0;})
            &&std::all_of(right.begin(),right.end(),[](float v){return v==0;}),0,0);
    }
    if (highRateOnly) return;
    check("high-ratio input cap remains bounded",!bridge.prepare(192000,44100,65537,2048,false),0,0);
    check("high-ratio target cap remains bounded",!bridge.prepare(192000,44100,4096,131073,false),0,0);
    for (const auto [outputRate, minimum] : {std::pair{192000,1926u}, std::pair{44100,1929u}})
    {
        const std::string label = "192000->" + std::to_string(outputRate) + " tracking target";
        check(label + " refuses lower operating inventory", !bridge.prepare(192000,outputRate,4096,minimum-1),minimum-1,minimum);
        check(label + " accepts declared minimum", bridge.prepare(192000,outputRate,4096,minimum),minimum,minimum);
        std::array<float,4096> input{}, output{};
        const float* in[]{input.data(),input.data()}; float* out[]{output.data(),output.data()};
        const uint32_t quantumInput = uint32_t(std::ceil(256.0*192000/outputRate));
        const bool healthy = bridge.push(in,minimum+quantumInput) && bridge.render(out,256);
        const auto d = bridge.diagnostics();
        check(label + " real nominal first quantum stays at zero correction", healthy && d.clockRatePath == 3
            && d.correctionPpm == 0 && d.underruns == 0 && d.overflows == 0,d.correctionPpm,0);
    }
    std::array<float,256> zero{},outL{},outR{};
    const float* in[]{zero.data(),zero.data()}; float* out[]{outL.data(),outR.data()};
    bool ok=bridge.prepare(192000,44100,256,1024,false);
    for(int n=0;n<4;++n) ok=bridge.push(in,256)&&ok;
    // At the minimum target an oversized output block lacks actual future input.
    // Whole-block preflight must latch shortage, emit silence and advance nothing.
    outL.fill(1);outR.fill(-1);
    const bool rendered=bridge.render(out,256); const auto d=bridge.diagnostics();
    check("high-ratio whole-block preflight rejects before emitting frames",ok&&!rendered&&d.status==aura::ClockBridge::Status::underrun
        &&d.underruns==1&&d.renderedFrames==0,static_cast<double>(d.renderedFrames),0);
    check("high-ratio preflight emits complete silence",std::all_of(outL.begin(),outL.end(),[](float v){return v==0;})
        &&std::all_of(outR.begin(),outR.end(),[](float v){return v==0;}),0,0);
    ok=bridge.prepare(192000,44100,256,1024,false);
    check("high-ratio push cap rejects before input access",ok&&!bridge.push(in,257)
        &&bridge.diagnostics().status==aura::ClockBridge::Status::invalidCall,0,0);
    ok=bridge.prepare(44100,192000,256,512,false);
    check("high-rate render cap rejects before output access",ok&&!bridge.render(out,65537)
        &&bridge.diagnostics().status==aura::ClockBridge::Status::invalidCall,0,0);
}
}
// Fixed packet phases from the retained native comparison; these checks guard
// startup modulation and the concrete post-calibration repair regression.
void startupReferenceTests()
{
    for (const auto phase : {0u, 144u})
    {
        aura::ClockBridge clock; bool healthy=clock.prepare(48000,48000,4096,1024,true,true);
        std::array<float,4096> input{},output{}; const float* in[]{input.data(),input.data()}; float* out[]{output.data(),output.data()};
        healthy=clock.push(in,1440)&&healthy;
        uint64_t nextPacket=1, rendered=0; double maximum=0;
        const uint64_t duration=phase ? 240000 : 576000;
        while(healthy && rendered<duration)
        {
            while(nextPacket*480+phase<=rendered+256 && healthy)
            { healthy=clock.push(in,480)&&healthy; ++nextPacket; }
            healthy=clock.render(out,256)&&healthy; rendered+=256;
            maximum=std::max(maximum,std::abs(clock.diagnostics().correctionPpm));
        }
        const auto d=clock.diagnostics();
        check("guarded startup admits clean packet phase "+std::to_string(phase),healthy&&d.startupReferenceState==1&&d.startupRepairReserveFrames<=256,d.startupReferenceInputFrames,256);
        if(!phase)
            check("phase startup avoids near-saturation frequency correction",healthy&&maximum<100,maximum,100);
        else
        {
            const auto before=d.pushedFrames;
            const auto repair=clock.pushCaptureRepair(in,640,in,480);
            const auto added=clock.diagnostics().pushedFrames-before;
            check("fixed post-reference gap640+packet480 retains repair room",repair==aura::ClockBridge::CaptureRepairResult::accepted&&added==1120,double(added),1120);
            check("positive startup credit never permits oversized known gap",clock.pushCaptureRepair(in,1025,in,480)==aura::ClockBridge::CaptureRepairResult::invalidData,1025,1024);
        }
    }
}

void retainedStartupReserveTests()
{
    struct Run
    {
        bool healthy = true;
        double maximumPpm = 0;
        aura::ClockBridge::Diagnostics diagnostics {};
        std::vector<float> pcm;
    };
    // Fixed source schedules retained from v187. Aggregate prefix is ordinary
    // push; individual packets are explicitly attested, including split/marker
    // challenges. No old acceptance thresholds are changed by these new tests.
    auto run = [](bool enabled, uint32_t prefix, uint32_t phase, uint32_t packet = 480,
                  bool split = false, bool nonclean = false, bool packetApi = true,
                  bool legacyFallback = false)
    {
        Run result; aura::ClockBridge clock;
        result.healthy = clock.prepare(48000,48000,4096,1024,true,true,enabled,legacyFallback);
        std::array<float,4096> input{}, output{};
        const float* in[]{input.data(),input.data()}; float* out[]{output.data(),output.data()};
        uint64_t source = 0, nextPacket = 1;
        auto push = [&](uint32_t count, bool capture, bool clean = true)
        {
            for (uint32_t n = 0; n < count; ++n)
                input[n] = float(.125 * std::sin(2*std::numbers::pi*997*source++/48000));
            result.healthy = (capture && packetApi ? clock.pushCapturePacket(in,count,clean)
                : clock.push(in,count)) && result.healthy;
        };
        push(prefix,false);
        for (uint64_t rendered = 0; result.healthy && rendered < 96000; rendered += 256)
        {
            while (nextPacket*packet+phase <= rendered+256 && result.healthy)
            {
                const bool clean = !(nonclean && nextPacket == 2);
                if (split && nextPacket % 2 == 0)
                { push(packet/2,true,clean); push(packet-packet/2,true,clean); }
                else push(packet,true,clean);
                ++nextPacket;
            }
            result.healthy = clock.render(out,256) && result.healthy;
            result.maximumPpm = std::max(result.maximumPpm,std::abs(clock.diagnostics().correctionPpm));
            result.pcm.insert(result.pcm.end(),output.begin(),output.begin()+256);
        }
        result.diagnostics = clock.diagnostics();
        return result;
    };
    for (const auto schedule : {std::pair{1440u,144u}, std::pair{1920u,384u}})
    {
        const auto ordinary = run(false,schedule.first,schedule.second,480,false,false,false);
        const auto capture = run(false,schedule.first,schedule.second);
        check("disabled reserve capture API exactly preserves ordinary push " + std::to_string(schedule.first),
            ordinary.healthy && capture.healthy && ordinary.pcm == capture.pcm
            && ordinary.diagnostics.correctionPpm == capture.diagnostics.correctionPpm
            && ordinary.diagnostics.startupReferenceInputFrames == capture.diagnostics.startupReferenceInputFrames
            && ordinary.diagnostics.pushedFrames == capture.diagnostics.pushedFrames,
            capture.diagnostics.correctionPpm,ordinary.diagnostics.correctionPpm);
        check("default correction actually uses publication rate " + std::to_string(schedule.first),
            capture.healthy && capture.diagnostics.clockRatePath == 3
            && !capture.diagnostics.experimentalClockRateRequested,
            capture.diagnostics.clockRatePath,3);
    }
    const auto reserve = run(true,1920,384);
    check("opt-in stable capture reserve follows original rejection",reserve.healthy
        && reserve.diagnostics.startupReferenceMode == 2 && reserve.diagnostics.startupReferenceState == 1
        && reserve.diagnostics.startupReferenceInputFrames > 256 && reserve.diagnostics.startupReferenceInputFrames <= 480,
        reserve.diagnostics.startupReferenceInputFrames,480);
    check("opt-in retained reserve reduces fixed1920 startup excursion",reserve.healthy && reserve.maximumPpm < 100,
        reserve.maximumPpm,100);
    check("adopted reserve publishes actual successful window without exclusion",reserve.diagnostics.startupReserveExclusion == 0
        && reserve.diagnostics.startupReserveObservedOutputFrames == 24000 && reserve.diagnostics.startupReservePacketFrames == 480
        && reserve.diagnostics.startupReserveMeanInputFrames == reserve.diagnostics.startupReferenceInputFrames,
        double(reserve.diagnostics.startupReserveObservedOutputFrames),24000);
    const auto excess = run(true,2112,432);
    check("explicit reserve policy can retain stationary prefix within declared10ms",excess.healthy
        && excess.diagnostics.startupReferenceMode == 2 && excess.diagnostics.startupReferenceInputFrames > 256
        && excess.diagnostics.startupReferenceInputFrames <= 480,excess.diagnostics.startupReferenceInputFrames,480);
    const auto unobserved = run(true,1920,384,480,false,false,false);
    check("ordinary aggregate pushes never invent capture cadence",unobserved.healthy
        && unobserved.diagnostics.startupReferenceMode == 0 && unobserved.diagnostics.startupReferenceState == 2,
        unobserved.diagnostics.startupReferenceInputFrames,0);
    const auto overTimeBudget = run(true,2304,0,960);
    check("stable20ms packet cannot enlarge explicit10ms reserve",overTimeBudget.healthy
        && overTimeBudget.diagnostics.startupReferenceMode == 0 && overTimeBudget.diagnostics.startupReferenceState == 2
        && overTimeBudget.diagnostics.startupMeanErrorInputFrames > 480
        && overTimeBudget.diagnostics.startupMeanErrorInputFrames < 960,
        overTimeBudget.diagnostics.startupMeanErrorInputFrames,480);
    check("10ms guard exposes offset budget without changing rejection",(overTimeBudget.diagnostics.startupReserveExclusion & 1) != 0,
        overTimeBudget.diagnostics.startupReserveExclusion,1);
    for (const bool nonclean : {false,true})
    {
        // These historical equality checks belong to the legacy PI branches.
        // The default now deliberately uses publication-rate tracking. An
        // explicit device-clock request without clock observations exercises
        // its unchanged PI fallback instead of comparing two different modes.
        const auto baseline = run(false,1440,144,480,!nonclean,nonclean,true,true);
        const auto opted = run(true,1440,144,480,!nonclean,nonclean);
        const auto rejected = run(true,1920,384,480,!nonclean,nonclean);
        const std::string label = nonclean ? "post-running nonclean packet" : "split480->240 packet sizes";
        check(label + " legacy fallback preserves eligible admission and exact PCM",baseline.healthy && opted.healthy
            && baseline.pcm == opted.pcm && opted.diagnostics.startupReferenceMode == 1
            && baseline.diagnostics.startupReferenceInputFrames == opted.diagnostics.startupReferenceInputFrames,
            opted.diagnostics.startupReferenceInputFrames,baseline.diagnostics.startupReferenceInputFrames);
        check(label + " disallows additional reserve after original rejection",rejected.healthy
            && rejected.diagnostics.startupReferenceMode == 0 && rejected.diagnostics.startupReferenceInputFrames == 0,
            rejected.diagnostics.startupReferenceInputFrames,0);
        check(label + " reports first optional exclusion",(rejected.diagnostics.startupReserveExclusion & (nonclean ? 16u : 32u)) != 0,
            rejected.diagnostics.startupReserveExclusion,nonclean ? 16 : 32);
    }
    // Loss between original rejection and delayed reserve admission must close
    // both observation routes. The known repair still publishes exactly once.
    aura::ClockBridge clock;
    std::array<float,4096> input{},output{}; const float* in[]{input.data(),input.data()}; float* out[]{output.data(),output.data()};
    bool healthy = clock.prepare(48000,48000,4096,1024,true,true,true) && clock.push(in,1920);
    uint64_t nextPacket=1; bool repaired=false;
    for (uint64_t rendered=0; healthy && rendered<96000; rendered+=256)
    {
        while (nextPacket*480+384<=rendered+256 && healthy)
        { healthy=clock.pushCapturePacket(in,480)&&healthy; ++nextPacket; }
        healthy=clock.render(out,256)&&healthy;
        if (!repaired && clock.diagnostics().startupReferenceState==2)
        {
            const auto before=clock.diagnostics().pushedFrames;
            const auto repair=clock.pushCaptureRepair(in,64,in,480);
            repaired=repair==aura::ClockBridge::CaptureRepairResult::accepted
                &&clock.diagnostics().pushedFrames-before==544;
        }
    }
    auto d=clock.diagnostics();
    check("known repair between original rejection and reserve seal prevents adoption",healthy && repaired
        &&d.startupReferenceState==3&&d.startupReferenceMode==0&&d.startupReferenceInputFrames==0,
        d.startupReferenceInputFrames,0);
    check("pending reserve repair reports loss exclusion",(d.startupReserveExclusion & 64) != 0,d.startupReserveExclusion,64);
    healthy=clock.prepare(48000,48000,4096,1024,true,true,true)&&clock.push(in,1920);
    nextPacket=1;repaired=false;uint32_t credit=0;
    for (uint64_t rendered=0; healthy && rendered<96000; rendered+=256)
    {
        while (nextPacket*480+480<=rendered+256 && healthy)
        { healthy=clock.pushCapturePacket(in,480)&&healthy; ++nextPacket; }
        healthy=clock.render(out,256)&&healthy; d=clock.diagnostics();
        if (!repaired && d.startupReferenceMode==2 && d.bufferedInputFrames<1100)
        {
            credit=d.startupRepairReserveFrames;
            const auto before=d.pushedFrames;
            repaired=clock.pushCaptureRepair(in,640,in,480)==aura::ClockBridge::CaptureRepairResult::accepted
                &&clock.diagnostics().pushedFrames-before==1120;
        }
    }
    d=clock.diagnostics();
    check("accepted optional reserve preserves bounded known640+480 repair",healthy&&repaired
        &&d.startupReferenceMode==2&&d.startupRepairReserveFrames==credit&&credit<=480,
        d.startupRepairReserveFrames,credit);
    check("optional reserve does not enlarge known hole limit",clock.pushCaptureRepair(in,1025,in,480)
        ==aura::ClockBridge::CaptureRepairResult::invalidData,1025,1024);
    const bool reset=clock.prepare(48000,48000,4096,1024,true,true,false);
    d=clock.diagnostics();
    check("stopped prepare clears both startup policies and fixed credit",reset&&d.startupReferenceState==0
        &&d.startupReferenceMode==0&&d.startupReferenceInputFrames==0&&d.startupRepairReserveFrames==0,
        d.startupRepairReserveFrames,0);
}

void sourceObservationTests()
{
    using Clock = aura::ClockBridge;
    auto sameState = [](const Clock::Diagnostics& a, const Clock::Diagnostics& b)
    {
        return a.status == b.status && a.bufferedInputFrames == b.bufferedInputFrames
            && a.correctionPpm == b.correctionPpm && a.pushedFrames == b.pushedFrames
            && a.renderedFrames == b.renderedFrames && a.underruns == b.underruns && a.overflows == b.overflows
            && a.recoveryEpisodes == b.recoveryEpisodes && a.insertedOutputFrames == b.insertedOutputFrames
            && a.recoveryActive == b.recoveryActive && a.startupInitialInputFrames == b.startupInitialInputFrames
            && a.startupMeanErrorInputFrames == b.startupMeanErrorInputFrames
            && a.startupObservedOutputFrames == b.startupObservedOutputFrames
            && a.startupReferenceInputFrames == b.startupReferenceInputFrames
            && a.startupReferenceState == b.startupReferenceState && a.startupRepairReserveFrames == b.startupRepairReserveFrames
            && a.startupReferenceMode == b.startupReferenceMode && a.clockRatePath == b.clockRatePath
            && a.clockRateFallbackReason == b.clockRateFallbackReason && a.clockRateReadinessFailure == b.clockRateReadinessFailure;
    };
    for (const auto inputRate : {48000u, 96000u})
    {
        Clock observed, plain;
        bool ok = observed.prepare(inputRate, 48000, 4096, 2048, true, true)
            && plain.prepare(inputRate, 48000, 4096, 2048, true, true);
        std::array<float,4096> left{}, right{};
        std::array<float,256> actualLeft{}, actualRight{}, referenceLeft{}, referenceRight{};
        const float* input[]{left.data(), right.data()};
        float* actual[]{actualLeft.data(), actualRight.data()}; float* reference[]{referenceLeft.data(), referenceRight.data()};
        Clock::SourceObservation observation;
        observation.sourceBacked = true; observation.acquiredHead = 999;
        const bool priming = observed.render(actual, 256, &observation);
        const bool plainPriming = plain.render(reference, 256);
        check("source observation priming is not source-backed " + std::to_string(inputRate),
            ok && !priming && !plainPriming && observation.called && observation.headAcquired
            && !observation.sourceBacked && !observation.syntheticRecovery && !observation.callSucceeded
            && observation.cursorBefore == observation.cursorAfter && observation.fractionBefore == observation.fractionAfter
            && observation.statusAfter == Clock::Status::priming && sameState(observed.diagnostics(), plain.diagnostics()), 0, 0);
        uint64_t sourceIndex = 0;
        auto push = [&](uint32_t frames)
        {
            for (uint32_t n = 0; n < frames; ++n, ++sourceIndex)
            {
                left[n] = float(.125 * std::sin(2 * std::numbers::pi * 997 * sourceIndex / inputRate));
                right[n] = float(.0625 * std::sin(2 * std::numbers::pi * 1321 * sourceIndex / inputRate));
            }
            const bool a = observed.pushCapturePacket(input, frames), b = plain.pushCapturePacket(input, frames);
            ok = a && b && ok;
        };
        push(2400);
        uint64_t published = 0;
        bool pcmEqual = true, stateEqual = true, arithmetic = true, labels = true;
        double maximumAdvanceError = 0;
        for (uint64_t j = 0; j < 128; ++j)
        {
            const uint64_t wanted = ((j + 1) * 256 * inputRate / 48000 / 480) * 480;
            while (published < wanted) { push(480); published += 480; }
            const bool a = observed.render(actual, 256, &observation), b = plain.render(reference, 256);
            ok = a && b && ok;
            pcmEqual &= std::memcmp(actualLeft.data(), referenceLeft.data(), sizeof(actualLeft)) == 0
                && std::memcmp(actualRight.data(), referenceRight.data(), sizeof(actualRight)) == 0;
            const auto d = observed.diagnostics(); stateEqual &= sameState(d, plain.diagnostics());
            const double advance = double(observation.cursorAfter - observation.cursorBefore)
                + observation.fractionAfter - observation.fractionBefore;
            maximumAdvanceError = std::max(maximumAdvanceError, std::abs(advance
                - 256 * observation.nominalRatio * (1 + observation.correctionPpmAfter * 1e-6)));
            arithmetic &= observation.acquiredHead == observed.publishedInputFrames() + uint64_t(d.filterLookaheadInputFrames - 1)
                && observation.correctionPpmAfter == d.correctionPpm
                && double(observation.acquiredHead - observation.cursorAfter) - observation.fractionAfter == d.bufferedInputFrames;
            labels &= observation.called && observation.headAcquired && observation.callSucceeded && observation.sourceBacked
                && !observation.syntheticRecovery && observation.requestedFrames == 256
                && observation.statusAfter == Clock::Status::running
                && observation.sourceCallBeginQpc == 0 && observation.sourceCallEndQpc == 0;
        }
        const std::string label = "source observation " + std::to_string(inputRate) + "->48000";
        check(label + " on/off PCM bytes identical", ok && pcmEqual, pcmEqual ? 1 : 0, 1);
        check(label + " on/off controller/status/counters identical", ok && stateEqual, stateEqual ? 1 : 0, 1);
        check(label + " actual acquired head and occupancy", ok && arithmetic, arithmetic ? 1 : 0, 1);
        check(label + " same-call source advance", ok && maximumAdvanceError < 1e-8, maximumAdvanceError, 1e-8);
        check(label + " successful source labels and caller-owned QPC", ok && labels, labels ? 1 : 0, 1);
        bool foundRecovery = false, recoveryPreserved = true;
        for (int n = 0; n < 80 && !foundRecovery; ++n)
        {
            const bool a = observed.render(actual, 256, &observation), b = plain.render(reference, 256);
            recoveryPreserved &= a == b && sameState(observed.diagnostics(), plain.diagnostics())
                && std::memcmp(actualLeft.data(), referenceLeft.data(), sizeof(actualLeft)) == 0
                && std::memcmp(actualRight.data(), referenceRight.data(), sizeof(actualRight)) == 0;
            foundRecovery = observation.syntheticRecovery;
        }
        check(label + " recovery labelled without source consumption", foundRecovery && recoveryPreserved
            && observation.callSucceeded && !observation.sourceBacked
            && observation.cursorBefore == observation.cursorAfter && observation.fractionBefore == observation.fractionAfter
            && observation.correctionPpmBefore == observation.correctionPpmAfter, foundRecovery ? 1 : 0, 1);
        left[0] = std::numeric_limits<float>::quiet_NaN();
        const bool rejectedA = !observed.push(input, 1), rejectedB = !plain.push(input, 1);
        const bool failedA = !observed.render(actual, 256, &observation), failedB = !plain.render(reference, 256);
        check(label + " terminal fault never source-backed", rejectedA && rejectedB && failedA && failedB
            && observation.called && !observation.headAcquired && !observation.sourceBacked && !observation.syntheticRecovery
            && !observation.callSucceeded && observation.statusAfter == Clock::Status::invalidCall
            && sameState(observed.diagnostics(), plain.diagnostics()), 0, 0);
    }
    Clock repaired; std::array<float,2400> zero{}; const float* input[]{zero.data(), zero.data()};
    bool ok = repaired.prepare(48000,48000,4096,2048,true,true) && repaired.pushCapturePacket(input,2400);
    const auto before = repaired.publishedInputFrames();
    const auto accepted = repaired.pushCaptureRepair(input,64,input,480);
    const auto after = repaired.publishedInputFrames();
    check("producer publication counter includes accepted gap plus packet", ok && accepted == Clock::CaptureRepairResult::accepted
        && before == 2400 && after == before + 64 + 480 && after == repaired.diagnostics().pushedFrames, double(after - before), 544);
    const auto rejected = repaired.pushCaptureRepair(input,2049,input,480);
    check("rejected repair does not publish source count", rejected == Clock::CaptureRepairResult::invalidData
        && repaired.publishedInputFrames() == after, double(repaired.publishedInputFrames() - after), 0);
}

namespace
{
double affineDriverBiasPpm = 0;
struct DriverFixture
{
    using Clock = aura::ClockBridge;
    Clock clock;
    std::array<float,4096> pcm{}, left{}, right{};
    const float* input[2]{pcm.data(),pcm.data()};
    float* output[2]{left.data(),right.data()};
    static constexpr uint64_t qpcOrigin = 1000000000;
    static constexpr uint64_t captureOrigin = (uint64_t(1) << 53) + 117;
    static constexpr uint64_t renderOrigin = (uint64_t(1) << 53) + 331;
    int tick = 0;
    bool ok = true;
    explicit DriverFixture(bool recovery = false)
    {
        ok = clock.prepare(48000,48000,4096,2048,true,recovery) && clock.push(input,2048);
    }
    static uint64_t captureFrame(int n, double ppm)
    { return captureOrigin + uint64_t(std::llround(double(n) * 480 * (1 + ppm * 1e-6))); }
    void capture(int n, double ppm = 100)
    { clock.observeCaptureClock(captureFrame(n,ppm),qpcOrigin + uint64_t(n)*100000); }
    void renderClock(int n, uint64_t frequency = 384000, bool accurate = true)
    { clock.observeRenderClock(renderOrigin + uint64_t(n)*3840,frequency,qpcOrigin + uint64_t(n)*100000,accurate); }
    void train(int until, double ppm = 100)
    { for (; tick <= until; ++tick) { capture(tick,ppm); renderClock(tick); } }
    Clock::Diagnostics block(bool refill = true, Clock::SourceObservation* observation = nullptr)
    {
        if (refill) ok = clock.push(input,256) && ok;
        ok = clock.render(output,256,observation) && ok;
        return clock.diagnostics();
    }
};
void defaultDriverChronologyTests()
{
    using Clock = aura::ClockBridge;
    DriverFixture fit;
    fit.train(1199); // First partial absolute bin is discarded; full bin13 not yet closed.
    auto d = fit.block();
    check("default driver discards startup partial QPC bin during nominal collection",fit.ok && d.clockRatePath==5 && (d.clockRateReadinessFailure&128),d.clockRatePath,5);
    fit.train(1650);
    Clock::SourceObservation observation;
    d = fit.block(true,&observation);
    const double expectedAdvance = 256*(1+observation.correctionPpmAfter*1e-6);
    const double actualAdvance = double(observation.cursorAfter-observation.cursorBefore)
        + observation.fractionAfter-observation.fractionBefore;
    check("default centered driver fit admits actual 384000-unit clock with exact large origins",fit.ok && d.clockRatePath==4
        && d.clockRateReadinessFailure==0 && std::abs(d.clockObservedCapturePpm-100)<.05 && std::abs(d.clockObservedRenderPpm)<1e-6,
        d.clockObservedCapturePpm,100);
    check("default driver preserves nominal source cursor arithmetic and original slew",observation.sourceBacked
        && std::abs(actualAdvance-expectedAdvance)<1e-9
        && std::abs(observation.correctionPpmAfter-observation.correctionPpmBefore)<=50*256.0/48000+1e-9,
        observation.correctionPpmAfter-observation.correctionPpmBefore,50*256.0/48000);

    fit.train(1999); // Both latest closed fits still bin13; next boundary is120s.
    fit.capture(2000); fit.renderClock(1999); // Exact tuple intentionally supplies no new freshness.
    d = fit.block();
    check("capture ahead at first closure retains prior without claiming fresh driver authority",fit.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&8),d.clockRateReadinessFailure,8);
    fit.renderClock(2000); d = fit.block();
    check("common-bin closure restores driver authority without mixing intervals",fit.ok && d.clockRatePath==4
        && d.clockRateReadinessFailure==0,d.clockRatePath,4);
    // A render closure can precede capture by one callback without discarding
    // the previous already matched, still fresh bin pair.
    fit.tick=2001; fit.train(2799);
    fit.renderClock(2800); d = fit.block();
    check("one endpoint closure skew retains only previously matched fresh pair",fit.ok && d.clockRatePath==4
        && d.clockRateReadinessFailure==0,d.clockRatePath,4);
    fit.capture(2800); d=fit.block();
    check("same-bin pair updates after counterpart closure",fit.ok && d.clockRatePath==4,d.clockRatePath,4);

    DriverFixture unmatched;
    unmatched.train(1999); unmatched.renderClock(2000); d=unmatched.block();
    check("first authority never combines two individually valid different bins during nominal collection",unmatched.ok && d.clockRatePath==5
        && (d.clockRateReadinessFailure&128) && !(d.clockRateReadinessFailure&3),d.clockRateReadinessFailure,128);
    unmatched.capture(2000); d=unmatched.block();
    check("first authority qualifies only after both full-bin IDs agree",unmatched.ok && d.clockRatePath==4,d.clockRatePath,4);

    for(int n=2801;n<=2811;++n) fit.renderClock(n);
    d=fit.block();
    check("capture progress older than100ms retains bounded driver prior",fit.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&16),d.clockRateReadinessFailure,16);
    fit.capture(2811); d=fit.block();
    check("capture observation gap discards old fit epoch while retaining bounded prior",fit.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&1),d.clockRateReadinessFailure,1);
    fit.tick=2812; fit.train(4450); d=fit.block();
    check("fresh complete common bin requalifies after capture gap",fit.ok && d.clockRatePath==4,d.clockRatePath,4);
    fit.renderClock(4451,384000,false); d=fit.block();
    check("inaccurate driver position invalidates render fit while retaining bounded prior",fit.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&2),d.clockRateReadinessFailure,2);
    fit.tick=4451; fit.train(6050); d=fit.block();
    check("render fit requalifies only with a new complete bin",fit.ok && d.clockRatePath==4,d.clockRatePath,4);
    fit.renderClock(6051,48000); d=fit.block();
    check("GetFrequency unit change invalidates previous render fit",fit.ok && d.clockRatePath==3
        && (d.clockRateReadinessFailure&2),d.clockRateReadinessFailure,2);

    DriverFixture startup;
    for(int n=0;n<300;++n) startup.clock.observeRenderClock(0,384000,DriverFixture::qpcOrigin+uint64_t(n)*100000);
    startup.tick=300; startup.train(1950); d=startup.block();
    check("startup-zero waiting never biases centered positive-position fit",startup.ok && d.clockRatePath==4
        && std::abs(d.clockObservedRenderPpm)<1e-6,d.clockObservedRenderPpm,1e-6);
    startup.clock.observeCaptureClock(1,DriverFixture::qpcOrigin+1951*uint64_t(100000)); d=startup.block();
    check("capture backward position starts a new unqualified epoch",startup.ok && d.clockRatePath==3
        && (d.clockRateReadinessFailure&1),d.clockRateReadinessFailure,1);
    // prepare on the same object must discard all admitted bins and pair epochs.
    const bool prepared=startup.clock.prepare(48000,48000,4096,2048,true) && startup.clock.push(startup.input,2048);
    d=startup.block();
    check("same-object prepare cannot retain old driver authority",prepared && startup.ok && d.clockRatePath==3
        && (d.clockRateReadinessFailure&3)==3,d.clockRateReadinessFailure,3);

    DriverFixture repaired;
    repaired.train(1650); repaired.block();
    const auto repair=repaired.clock.pushCaptureRepair(repaired.input,64,repaired.input,256);
    const double before=repaired.clock.diagnostics().correctionPpm;
    d=repaired.block(false);
    check("accepted source repair discards timing qualification and holds applied rate",repaired.ok
        && repair==Clock::CaptureRepairResult::accepted && d.clockRatePath==3 && (d.clockRateReadinessFailure&3)==3
        && d.correctionPpm==before,d.correctionPpm-before,0);
    repaired.train(3350); d=repaired.block();
    check("repair requalification uses a new complete common bin",repaired.ok && d.clockRatePath==4,d.clockRatePath,4);
    // Repeat an identical tuple while consuming >100ms; it cannot refresh rate
    // authority. A bounded aged prior remains subordinate to FIFO/ASRC guards.
    for(int n=0;n<20;++n)
    {
        repaired.renderClock(3350); d=repaired.block();
    }
    check("duplicate render tuples cannot preserve fresh authority indefinitely",repaired.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&32),d.clockRateReadinessFailure,32);

    DriverFixture stalled;
    stalled.train(1650); stalled.block();
    for(int n=1651;n<=1661;++n)
    {
        stalled.capture(n);
        stalled.clock.observeRenderClock(DriverFixture::renderOrigin+1650*uint64_t(3840),384000,
            DriverFixture::qpcOrigin+uint64_t(n)*100000);
        if(n==1655) { d=stalled.block();
            check("legal equal render positions supply no zero-rate fit sample",stalled.ok && d.clockRatePath==4
                && std::abs(d.clockObservedRenderPpm)<1e-6,d.clockObservedRenderPpm,1e-6); }
    }
    d=stalled.block();
    check("advancing observation QPC cannot refresh stalled render progress",stalled.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&32),d.clockRateReadinessFailure,32);

    DriverFixture missingA, missingB;
    bool identical=true;
    for(int n=0;n<12;++n)
    {
        missingA.clock.observeCaptureClock(1000+n,0);
        missingA.clock.observeRenderClock(1000+n,384000,0,false);
        auto a=missingA.block(), b=missingB.block();
        identical=identical && std::memcmp(missingA.left.data(),missingB.left.data(),256*sizeof(float))==0
            && std::memcmp(missingA.right.data(),missingB.right.data(),256*sizeof(float))==0
            && a.correctionPpm==b.correctionPpm && a.pushedFrames==b.pushedFrames && a.renderedFrames==b.renderedFrames;
    }
    check("missing timing preserves publication fallback PCM and source counts",missingA.ok && missingB.ok && identical,identical?1:0,1);

    DriverFixture shortage(true);
    shortage.train(1650); shortage.block(false);
    bool recovery=false,held=false;
    for(int n=0;n<20 && !recovery;++n)
    {
        shortage.capture(1651+n); shortage.renderClock(1651+n);
        shortage.block(false,&observation);
        recovery=observation.syntheticRecovery;
        if(recovery) held=observation.cursorBefore==observation.cursorAfter && observation.fractionBefore==observation.fractionAfter
            && observation.correctionPpmBefore==observation.correctionPpmAfter;
    }
    check("driver proposal cannot commit through synthetic recovery preflight",shortage.ok && recovery && held,held?1:0,1);

    DriverFixture affine;
    affine.train(1650);
    // TRUE source publication remains exactly256/256 at nominal zero drift.
    // These coherent synthetic driver tuples nevertheless assert +100ppm.
    // No timestamp fit can identify this affine calibration error internally.
    for(int n=0;n<420;++n)
    {
        const uint64_t qpc=DriverFixture::qpcOrigin+1651*uint64_t(100000)+uint64_t(n)*256*10000000/48000;
        const double seconds=double(qpc-DriverFixture::qpcOrigin)/1e7;
        affine.clock.observeCaptureClock(DriverFixture::captureOrigin+uint64_t(std::llround(seconds*48000*1.0001)),qpc);
        affine.clock.observeRenderClock(DriverFixture::renderOrigin+uint64_t(std::llround(seconds*384000)),384000,qpc);
        d=affine.block();
    }
    affineDriverBiasPpm=d.correctionPpm;
    check("coherent affine false-rate counterexample remains explicitly unqualified",affine.ok && d.clockRatePath==4
        && std::abs(affineDriverBiasPpm)>5,affineDriverBiasPpm,5);
}
void initialDriverAcquisitionTests()
{
    using Clock = aura::ClockBridge;
    DriverFixture pending;
    pending.capture(0); pending.renderClock(0);
    auto d=pending.block();
    check("one positive clock anchor per endpoint cannot begin initial collection",pending.ok && d.clockRatePath==3,d.clockRatePath,3);
    pending.capture(1); pending.renderClock(1); d=pending.block();
    check("two real progressing tuples begin nominal collection",pending.ok && d.clockRatePath==5
        && d.correctionPpm==0,d.clockRatePath,5);
    pending.capture(2); d=pending.block();
    check("small capture-ahead ordering skips one acquisition callback",pending.ok && d.clockRatePath==3
        && (d.clockRateReadinessFailure&8),d.clockRatePath,3);
    pending.renderClock(2); d=pending.block();
    check("transient ordering does not permanently veto initial collection",pending.ok && d.clockRatePath==5,d.clockRatePath,5);
    pending.clock.invalidateCaptureClock(); pending.capture(3); pending.renderClock(3);
    pending.capture(4); pending.renderClock(4); d=pending.block();
    check("coherent capture epoch change closes initial collection without restart",pending.ok && d.clockRatePath==3,d.clockRatePath,3);

    // Genuine480-frame endpoint demand retains the256-frame source quantum
    // offset between callbacks. Capture source/count and timestamp chronology
    // both have declared accurate+100ppm drift; no private moments are forced.
    Clock live;
    std::array<float,4096> pcm{}, left{}, right{};
    const float* input[]{pcm.data(),pcm.data()}; float* output[]{left.data(),right.data()};
    bool healthy=live.prepare(48000,48000,4096,4096,true);
    uint64_t sourceIndex=0;
    auto push=[&](uint32_t frames)
    {
        for(uint32_t i=0;i<frames;++i) pcm[i]=float(.125*std::sin(2*std::numbers::pi*997*sourceIndex++/48000));
        healthy=live.pushCapturePacket(input,frames)&&healthy;
    };
    push(4096); live.invalidateCaptureClock(); // Retained ordinary first dirty startup record.
    uint64_t published=0;
    uint32_t quantumRemaining=0;
    bool nominalAcrossSeal=true, fullFit=false, sourceHealthy=true;
    double maximumBeforeFit=0;
    for(int tick=0;tick<=1650 && healthy;++tick)
    {
        const auto end=uint64_t(std::floor((tick+1)*480.0*1.0001));
        const auto qpc=DriverFixture::qpcOrigin+uint64_t(tick)*100000;
        live.observeRenderClock(DriverFixture::renderOrigin+uint64_t(tick)*3840,384000,qpc);
        push(uint32_t(end-published));
        live.observeCaptureClock(DriverFixture::captureOrigin+published,qpc);
        published=end;
        uint32_t demand=480;
        while(demand && healthy)
        {
            if(!quantumRemaining)
            {
                Clock::SourceObservation observation;
                healthy=live.render(output,256,&observation)&&healthy;
                sourceHealthy=sourceHealthy && observation.sourceBacked && !observation.syntheticRecovery;
                d=live.diagnostics(); quantumRemaining=256;
                if(tick>=2 && tick<1200)
                {
                    nominalAcrossSeal=nominalAcrossSeal && d.clockRatePath==5;
                    maximumBeforeFit=std::max(maximumBeforeFit,std::abs(d.correctionPpm));
                }
                if(d.clockRatePath==4) fullFit=true;
            }
            const auto used=std::min(demand,quantumRemaining);
            demand-=used; quantumRemaining-=used;
        }
    }
    d=live.diagnostics();
    check("initial accurate100ppm480callback stream keeps nominal through first publication seal",healthy
        && nominalAcrossSeal && maximumBeforeFit==0,maximumBeforeFit,0);
    check("initial accurate100ppm stream reaches original full-fit authority and slew",healthy && fullFit
        && d.clockRatePath==4 && std::abs(d.correctionPpm-100)<.05,d.correctionPpm,100);
    check("initial real source preserves quantum offset and FIFO/source safety",healthy && sourceHealthy
        && quantumRemaining==96 && d.underruns==0 && d.overflows==0 && d.insertedOutputFrames==0,
        quantumRemaining,96);

    // Healthy but ahead capture ordering keeps driver selection unavailable
    // across the actual absolute-bin deadline. It cannot refresh that deadline.
    DriverFixture deadline;
    deadline.train(10); d=deadline.block();
    bool waited=d.clockRatePath==5;
    for(int n=11;n<=1211;++n)
    {
        deadline.capture(n+1); deadline.renderClock(n);
        if(n==1205) { d=deadline.block(); waited=waited && d.clockRatePath==3; }
    }
    d=deadline.block();
    deadline.clock.invalidateCaptureClock(); deadline.capture(1213); deadline.renderClock(1213);
    deadline.capture(1214); deadline.renderClock(1214); d=deadline.block();
    check("absolute initial deadline cannot be renewed after closure or new epoch",deadline.ok && waited
        && d.clockRatePath==3,d.clockRatePath,3);

    DriverFixture rejected;
    rejected.train(10,1000); d=rejected.block();
    const bool began=d.clockRatePath==5;
    rejected.train(1200,1000); d=rejected.block();
    const bool stopped=d.clockRatePath==3;
    rejected.clock.invalidateCaptureClock(); rejected.capture(1202); rejected.renderClock(1202);
    rejected.capture(1203); rejected.renderClock(1203); d=rejected.block();
    check("rejected complete driver fit closes nominal collection without re-entry",rejected.ok && began && stopped
        && d.clockRatePath==3,d.clockRatePath,3);

    DriverFixture repaired;
    repaired.train(10); repaired.block();
    const auto repair=repaired.clock.pushCaptureRepair(repaired.input,64,repaired.input,256);
    d=repaired.block(false);
    repaired.capture(11); repaired.renderClock(11); repaired.capture(12); repaired.renderClock(12); d=repaired.block();
    check("accepted repair ends initial collection instead of granting another deadline",repaired.ok
        && repair==Clock::CaptureRepairResult::accepted && d.clockRatePath==3,d.clockRatePath,3);

    DriverFixture shortage(true);
    shortage.train(10); shortage.block(false);
    Clock::SourceObservation observation;
    bool recovered=false,held=false;
    for(int n=11;n<31 && !recovered;++n)
    {
        shortage.capture(n); shortage.renderClock(n); shortage.block(false,&observation);
        recovered=observation.syntheticRecovery;
        if(recovered) held=observation.cursorBefore==observation.cursorAfter
            && observation.fractionBefore==observation.fractionAfter
            && observation.correctionPpmBefore==observation.correctionPpmAfter;
    }
    shortage.capture(32); shortage.renderClock(32); shortage.capture(33); shortage.renderClock(33);
    shortage.clock.push(shortage.input,1024); d=shortage.block();
    check("initial preflight recovery holds source/rate and retires acquisition",shortage.ok && recovered && held
        && d.clockRatePath==3,d.clockRatePath,3);

    // The first existing publication seal ends never-started initial eligibility.
    DriverFixture missing;
    for(int n=0;n<1501;++n) missing.block(); //8.005successful output seconds, clocks absent.
    missing.capture(0); missing.renderClock(0); missing.capture(1); missing.renderClock(1); d=missing.block();
    check("genuinely missing clock publication seal forbids arbitrary late nominal hold",missing.ok && d.clockRatePath==3,d.clockRatePath,3);
}
void retainedDriverTransitionTests()
{
    using Clock = aura::ClockBridge;
    // Real public PCM pushes/renders; faster output bursts than observed device
    // time deliberately exercise the conservative output-extent ceiling. This
    // schedule is not clock calibration or an accurate physical drift claim.
    DriverFixture budget;
    budget.ok=budget.clock.prepare(48000,48000,4096,4096,true) && budget.clock.push(budget.input,4096);
    budget.train(1650); auto d=budget.block();
    const double admittedRelative=(1+d.clockObservedCapturePpm*1e-6)
        /(1+d.clockObservedRenderPpm*1e-6)-1;
    const double priorPpm=admittedRelative*1e6;
    check("retained prior requires a complete matched source-successful driver fit",budget.ok && d.clockRatePath==4
        && std::abs(priorPpm-100)<.05,priorPpm,100);
    uint64_t sample=0;
    auto fill=[&](uint32_t frames)
    {
        for(uint32_t i=0;i<frames;++i)
            budget.pcm[i]=float(.125*std::sin(2*std::numbers::pi*997*sample++/48000));
    };
    // Positive inventory drives the ORIGINAL trim to+5ppm. A stored applied
    // correction/trim would integrate it rather than retain the raw prior.
    for(int n=0;n<4;++n) { fill(4096); budget.ok=budget.clock.push(budget.input,4096)&&budget.ok; }
    bool heldBasis=true, sourceArithmetic=true, sameKeyReady=false, oldKeyCannotRearm=false;
    double maximumHeld=0;
    int firstExpiry=0;
    for(int i=1;i<=3050 && budget.ok;++i)
    {
        const uint64_t renderQpc=DriverFixture::qpcOrigin+1650*uint64_t(100000)+uint64_t(i)*10000;
        // Two explicit ready callbacks use the SAME previously closed bin key:
        // one inside the hold, and one after its attempted-output expiry.
        const bool ready=i==800 || i==3025;
        const uint64_t captureQpc=renderQpc+(ready?0:1000);
        const double captureSeconds=double(captureQpc-DriverFixture::qpcOrigin)/1e7;
        const double renderSeconds=double(renderQpc-DriverFixture::qpcOrigin)/1e7;
        budget.clock.observeCaptureClock(DriverFixture::captureOrigin
            +uint64_t(std::llround(captureSeconds*48000*1.0001)),captureQpc);
        budget.clock.observeRenderClock(DriverFixture::renderOrigin
            +uint64_t(std::llround(renderSeconds*384000)),384000,renderQpc);
        fill(256);
        Clock::SourceObservation observation;
        d=budget.block(true,&observation);
        const double advance=double(observation.cursorAfter-observation.cursorBefore)
            +observation.fractionAfter-observation.fractionBefore;
        sourceArithmetic=sourceArithmetic && observation.sourceBacked && !observation.syntheticRecovery
            && std::abs(advance-256*(1+observation.correctionPpmAfter*1e-6))<1e-9
            && std::abs(observation.correctionPpmAfter-observation.correctionPpmBefore)<=50*256.0/48000+1e-9;
        if(i==800) sameKeyReady=d.clockRatePath==4;
        if(i<3019 && !ready)
        {
            heldBasis=heldBasis && d.clockRatePath==6
                && std::abs(d.clockObservedCapturePpm-priorPpm)<1e-6 && std::abs(d.clockObservedRenderPpm)<1e-6;
            maximumHeld=std::max(maximumHeld,std::abs(d.correctionPpm));
        }
        if(!ready && d.clockRatePath==3 && !firstExpiry) firstExpiry=i;
        if(i==3026) oldKeyCannotRearm=d.clockRatePath==3;
    }
    check("aged driver prior keeps original pair basis rather than refreshing unavailable clocks",budget.ok && heldBasis,heldBasis?1:0,1);
    check("raw retained drift adds original trim once rather than integrating applied correction",budget.ok
        && maximumHeld<=priorPpm+5+1e-6 && maximumHeld>priorPpm+4,maximumHeld,priorPpm+5);
    check("same closed driver key cannot renew16.1 attempted-output-second ceiling",budget.ok && sameKeyReady
        && firstExpiry==3019,firstExpiry*256.0/48000,16.1);
    check("expired committed key cannot rearm through a later same-bin ready callback",budget.ok && oldKeyCannotRearm,oldKeyCannotRearm?1:0,1);
    check("retained path preserves source cursor kernel slew and original FIFO safety",budget.ok && sourceArithmetic
        && d.underruns==0 && d.overflows==0 && d.insertedOutputFrames==0,sourceArithmetic?1:0,1);

    DriverFixture absent;
    absent.train(1650); absent.block();
    int absentExpiry=0;
    const auto firstCapture=DriverFixture::captureFrame(1650,100);
    for(int i=1;i<=3030 && absent.ok;++i)
    {
        absent.clock.observeCaptureClock(firstCapture+uint64_t(i)*256,0);
        absent.clock.observeRenderClock(DriverFixture::renderOrigin+1650*uint64_t(3840)+uint64_t(i)*2048,384000,0);
        d=absent.block();
        if(d.clockRatePath==3 && !absentExpiry) absentExpiry=i;
    }
    check("repeated missing QPC epochs cannot renew output-extent expiry",absent.ok && absentExpiry==3019
        && d.clockRatePath==3,absentExpiry*256.0/48000,16.1);

    // True source-coordinate/disruption events revoke even if their clock time
    // is simultaneously invalid; none is allowed to masquerade as QPC-only loss.
    DriverFixture timestamp;
    timestamp.train(1650); timestamp.block();
    timestamp.clock.observeCaptureClock(DriverFixture::captureFrame(1651,100),
        DriverFixture::qpcOrigin+1650*uint64_t(100000)-21715);
    timestamp.renderClock(1651); d=timestamp.block();
    check("contiguous capture frames with backward QPC retain bounded older driver prior",timestamp.ok && d.clockRatePath==6
        && (d.clockRateReadinessFailure&1) && std::abs(d.clockObservedCapturePpm-100)<.05,d.clockRatePath,6);
    timestamp.tick=1652; timestamp.train(3350); d=timestamp.block();
    check("new complete matched bin replaces retained prior with fresh driver authority",timestamp.ok && d.clockRatePath==4
        && d.clockRateReadinessFailure==0,d.clockRatePath,4);
    timestamp.clock.observeCaptureClock(1,DriverFixture::qpcOrigin+3350*uint64_t(100000)-10000);
    timestamp.renderClock(3351); d=timestamp.block();
    check("combined capture frame and QPC regression revokes source-qualified prior",timestamp.ok && d.clockRatePath==3,d.clockRatePath,3);

    DriverFixture dirty;
    dirty.train(1650); dirty.block();
    dirty.ok=dirty.clock.pushCapturePacket(dirty.input,256,false)&&dirty.ok; d=dirty.block(false);
    check("nonclean capture source publishes disruption before head and revokes prior",dirty.ok && d.clockRatePath==3
        && (d.clockRateReadinessFailure&1),d.clockRatePath,3);

    DriverFixture counter;
    counter.train(1650); counter.block();
    counter.clock.observeRenderClock(1,384000,DriverFixture::qpcOrigin+1650*uint64_t(100000)-10000);
    d=counter.block();
    check("combined render device position and QPC regression revokes prior",counter.ok && d.clockRatePath==3,d.clockRatePath,3);

    DriverFixture rejected;
    rejected.train(1650); rejected.block();
    rejected.clock.invalidateCaptureClock();
    rejected.tick=1651; rejected.train(3350,1000); d=rejected.block();
    check("rejected complete capture fit revokes retained prior rather than extending hold",rejected.ok && d.clockRatePath==3
        && (d.clockRateReadinessFailure&1),d.clockRatePath,3);

    Clock uncommitted;
    std::array<float,4096> zero{}, left{}, right{};
    const float* input[]{zero.data(),zero.data()}; float* output[]{left.data(),right.data()};
    bool ok=uncommitted.prepare(48000,48000,4096,2048,true);
    for(int n=0;n<=1650;++n)
    {
        uncommitted.observeCaptureClock(DriverFixture::captureFrame(n,100),DriverFixture::qpcOrigin+uint64_t(n)*100000);
        uncommitted.observeRenderClock(DriverFixture::renderOrigin+uint64_t(n)*3840,384000,DriverFixture::qpcOrigin+uint64_t(n)*100000);
    }
    Clock::SourceObservation observation;
    const bool priming=!uncommitted.render(output,256,&observation) && !observation.sourceBacked;
    uncommitted.invalidateCaptureClock();
    ok=uncommitted.push(input,2048)&&ok;
    ok=uncommitted.render(output,256,&observation)&&ok;
    d=uncommitted.diagnostics();
    check("fit observed without source-success cannot arm retained driver prior",ok && priming && observation.sourceBacked
        && d.clockRatePath==3,d.clockRatePath,3);
}

// A bounded v1045 content slice: both new equal-rate paths actually process,
// the new largest down/up ratios, both integer and cross-family conversions,
// and the adjacent 352.8/384 family pair. All 28 newly admitted directed pairs
// still receive the independent rate/support/capacity checks above.
constexpr std::array<std::pair<uint32_t,uint32_t>,10> highRateContentPairs{{
    {384000,44100},{352800,44100},{384000,48000},{352800,48000},
    {44100,384000},{48000,352800},{384000,384000},{352800,352800},
    {384000,352800},{352800,384000}}};

void contentPairTests(uint32_t input, uint32_t output)
{
    const std::array<double,2> rates{double(input),double(output)};
    const std::string label=std::to_string(input)+"->"+std::to_string(output);
    auto dc=simulate(rates[0],rates[1],2,1000,0,false,true);
    check(label+" DC error",dc.ok&&dc.dcError<1e-5,dc.dcError,1e-5);
    auto tone=simulate(rates[0],rates[1],2,1000,0,false);
    const double db=20*std::log10(std::max(1e-30,tone.amplitude)/.25);
    check(label+" 1kHz amplitude dB",tone.ok&&std::abs(db)<.002,db,.002);
    check(label+" 1kHz phase degrees",tone.ok&&std::abs(tone.phaseDegrees)<.02,tone.phaseDegrees,.02);
    check(label+" unequal-block stream continuous",tone.ok&&tone.diagnostics.underruns==0&&tone.diagnostics.overflows==0,
        static_cast<double>(tone.diagnostics.renderedFrames),2*rates[1]);
    if(input>output)
    {
        const double sourceFrequency=.505*rates[1];
        // Keep the original frequency, warmup, fitting window and -85dB gate:
        // source is 1% above destination Nyquist, never a safer alias tone.
        auto alias=simulate(rates[0],rates[1],2,sourceFrequency,0,false);
        const double aliasDb=20*std::log10(std::max(1e-30,alias.amplitude)/.25);
        check(label+" near-Nyquist folded tone dB",alias.ok&&aliasDb< -85,aliasDb,-85);
    }
    if ((input==44100 && output==192000) || (input==44100 && output>=352800)
        || (input==48000 && output==352800))
    {
        auto image=simulate(input,output,2,1000,0,false,false,input-1000.0);
        const double imageDb=20*std::log10(std::max(1e-30,image.amplitude)/.25);
        check(label+" first reconstruction image dB",image.ok&&imageDb< -85,imageDb,-85);
    }
    if ((input==192000 && output==44100)||(input==44100 && output==192000)
        ||(input==176400 && output==88200)||(input==88200 && output==176400)
        ||(input>=352800 && (output<=48000 || input==output)))
    {
        auto upperTone=simulate(input,output,2,10000,0,false);
        const double upperDb=20*std::log10(std::max(1e-30,upperTone.amplitude)/.25);
        check(label+" 10kHz amplitude dB",upperTone.ok&&std::abs(upperDb)<.002,upperDb,.002);
        check(label+" 10kHz phase degrees",upperTone.ok&&std::abs(upperTone.phaseDegrees)<.02,upperTone.phaseDegrees,.02);
    }
}

void highRateContentTests()
{
    for (const auto [input,output] : highRateContentPairs) contentPairTests(input,output);
}
}

int main(int argc, char** argv)
{
    const bool observationOnly = argc == 2 && std::string(argv[1]) == "--source-observation-only";
    const bool highRateOnly = argc == 2 && std::string(argv[1]) == "--high-rate-only";
    if (highRateOnly)
    {
        rateAndSupportTests(true);
        highRateContentTests();
    }
    else
    {
    sourceObservationTests();
    silentRetargetTests(false);
    silentRetargetTests(true);
    crossRateSilentRetargetTest(44100, "48 to 44.1 kHz");
    crossRateSilentRetargetTest(88200, "48 to 88.2 kHz");
    crossRateSilentRetargetTest(96000, "48 to 96 kHz");
    if (!observationOnly)
    {
    initialDriverAcquisitionTests();
    defaultDriverChronologyTests();
    retainedDriverTransitionTests();
    // Fixed acceptance limits declared before measurements. These are narrow
    // synthetic tests, not claims of perceptual transparency or full-band flatness.
    impulseLatency();faultTests();capacityRejectionTests();startupSilenceTrimTests();boundedRecoveryTests();idleRecoveryTests();idleQueueTrimTests();repeatedIdleRecoveryTests();startupSlewTests();startupReferenceTests();retainedStartupReserveTests();rateAndSupportTests();
    // Preserve the original 30 content pairs, then append the 28 new pairs.
    for(const auto input : legacySampleRates) for(const auto output : legacySampleRates)
    {
        if(input==output)continue;
        contentPairTests(input,output);
    }
    for(const auto input : aura::audioSampleRates) for(const auto output : aura::audioSampleRates)
        if(input>192000 || output>192000) contentPairTests(input,output);
    for(const auto input : {48000,192000}) for(double drift:{-100.0,100.0})
    {
        const int output=input==48000?48000:44100;
        auto m=simulate(input,output,60,1000,drift,true);
        const std::string label=(input==48000?std::string():std::to_string(input)+"->"+std::to_string(output)+" ")
            +std::to_string((int)drift)+"ppm 60s";
        check(label+" no FIFO faults",m.ok&&m.diagnostics.underruns==0&&m.diagnostics.overflows==0,static_cast<double>(m.diagnostics.renderedFrames),60.0*output);
        check(label+" ratio direction and convergence",m.diagnostics.correctionPpm*drift>0&&std::abs(m.diagnostics.correctionPpm-drift)<30,m.diagnostics.correctionPpm,drift);
        check(label+" lower occupancy bound",m.minimumFill>1024,m.minimumFill,1024);
        check(label+" upper occupancy bound",m.maximumFill<3072,m.maximumFill,3072);
        // Always retain counters and extrema above even if a prior check failed.
    }
    }
    }
    int failed=0;for(auto& r:results)if(!r.pass)++failed;
    std::cout<<std::setprecision(12)<<"{\n  \"failed\": "<<failed
        <<",\n  \"mode\": \""<<(highRateOnly?"high-rate-only":observationOnly?"source-observation-only":"full")
        <<"\",\n  \"legacyAdmissionPairs\": "<<(highRateOnly||observationOnly?0:36)
        <<",\n  \"newAdmissionPairs\": "<<(observationOnly?0:28)
        <<",\n  \"legacyContentPairs\": "<<(highRateOnly||observationOnly?0:30)
        <<",\n  \"highRateContentPairs\": "<<(highRateOnly?highRateContentPairs.size():observationOnly?0:28)
        <<",\n  \"filter\": {\"legacyTaps\": "<<aura::ClockBridge::taps<<", \"maximumTaps\": "<<2*aura::ClockBridge::filterLookaheadForRates(384000,44100)<<", \"phases\": "<<aura::ClockBridge::phases<<", \"beta\": 10.5, \"cutoffNyquistFraction\": 0.94},\n  \"cases\": [\n";
    for(size_t i=0;i<results.size();++i){auto& r=results[i];std::cout<<"    {\"name\": \""<<r.name<<"\", \"passed\": "<<(r.pass?"true":"false")<<", \"value\": "<<r.value<<", \"limit\": "<<r.limit<<"}"<<(i+1<results.size()?",":"")<<"\n";}
    std::cout<<"  ],\n  \"affineDriverBiasDiagnostic\": ";
    if (highRateOnly || observationOnly) std::cout<<"{\"executed\":false}";
    else std::cout<<"{\"executed\":true,\"qualification\": \"UNQUALIFIED\", \"truePublicationDriftPpm\": 0, \"reportedDriverDriftPpm\": 100, \"appliedCorrectionPpm\": "
        <<affineDriverBiasPpm<<", \"originalQualityLimitPpm\": 5, \"oldQualityCriterionPassed\": "<<(std::abs(affineDriverBiasPpm)<=5?"true":"false")<<"}";
    std::cout<<",\n  \"claimLimit\": \"Synthetic sequential SPSC schedule; high-rate-only checks 28 new directed-pair admission boundaries and 10 representative content pairs, without long drift or driver chronology. Driver authority assumes accurate API chronology, not universal timestamp calibration. No hardware, concurrent-thread stress, perceptual transparency, full-band passband, or realtime CPU deadline claim.\"\n}\n";
    return failed?1:0;
}
