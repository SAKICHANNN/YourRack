#include "transport/GraphHandoff.h"
#include "transport/WasapiRenderBuffer.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace aura::transport;
namespace
{
using Phase = GraphHandoff::Phase;
struct Result { std::string name; bool passed; };
std::vector<Result> results;
void check(const std::string& name, bool passed) { results.push_back({name, passed}); std::cerr << (passed ? "PASS " : "FAIL ") << name << '\n'; }
bool samplesNear(float a, float b) { return std::isfinite(a) && std::abs(a - b) <= .000002f; }
float expectedFade(uint64_t position, uint32_t duration)
{
    const double remaining = 1 - double(position) / duration;
    return float(1 - remaining * remaining * (3 - 2 * remaining));
}
float signal(uint64_t sample, int channel) { return .1f + float(sample % 8192) / 32768 + .01f * float(channel); }
std::unique_ptr<Shared> channel(uint32_t latency = 0, uint32_t rate = 48000)
{
    auto result = std::make_unique<Shared>(); result->ownerPid = GetCurrentProcessId();
    result->latencySamples = latency; result->sampleRate = result->preparedSampleRate = rate;
    result->historyKind = HistoryKind::finite; result->historySamples = result->warmupCoverageSamples = latency;
    InterlockedExchange(&result->ready, 1); return result;
}
void historyContract(Shared& shared, HistoryKind kind, uint64_t coverage)
{
    shared.historyKind = kind; shared.warmupCoverageSamples = coverage;
    shared.historySamples = kind == HistoryKind::finite ? coverage : 0;
}
enum class Defect { none, drop, future, shortPacket, flags, nan, lateOnly, lateThenExact };
// A deterministic DSP worker between callbacks. Real per-sample delay history
// starts empty for each candidate; ready and callback time cannot warm it.
struct Worker
{
    Shared* shared;
    float gain;
    uint32_t latency;
    std::vector<float> history;
    uint64_t samples = 0, first = 0, next = 0, processed = 0;
    bool exactInput = true;
    Defect defect = Defect::none;
    Worker(Shared* s, float g) : shared(s), gain(g), latency(s->latencySamples), history(size_t(latency) * 2, 0) {}
    bool drain()
    {
        if (!shared) return true;
        Packet packet; bool okay = true;
        for (uint32_t count = 0; count < capacity && pop(shared->input, packet); ++count)
        {
            if (!first) first = next = packet.sequence;
            exactInput &= packet.sequence == next++ && packet.count == frames && packet.flags == 0;
            for (uint32_t i = 0; i < frames; ++i)
            {
                for (int c = 0; c < 2; ++c)
                {
                    const float input = packet.audio[c][i];
                    exactInput &= input == signal((packet.sequence - 1) * frames + i, c);
                    float value = input;
                    if (latency)
                    {
                        const size_t index = size_t(samples % latency) * 2 + size_t(c);
                        value = history[index]; history[index] = input;
                    }
                    packet.audio[c][i] = value * gain;
                }
                ++samples;
            }
            ++processed;
            if (defect == Defect::drop) continue;
            if (defect == Defect::future) ++packet.sequence;
            if (defect == Defect::shortPacket) --packet.count;
            if (defect == Defect::flags) packet.flags = 1;
            if (defect == Defect::nan) packet.audio[0][0] = std::numeric_limits<float>::quiet_NaN();
            if (defect == Defect::lateOnly || defect == Defect::lateThenExact)
            {
                auto late = packet;
                // Decrementing each new sequence could later coincide with a
                // valid q-delayed deadline. A late-only producer stays below
                // the candidate epoch for every output it publishes.
                late.sequence = defect == Defect::lateOnly ? first - 1 : packet.sequence - 1;
                okay &= push(shared->output, late);
                if (defect == Defect::lateOnly) continue;
            }
            okay &= push(shared->output, packet);
        }
        return okay;
    }
};
struct Rig
{
    std::unique_ptr<Shared> old, fresh;
    Worker oldWorker, newWorker;
    GraphHandoff graph;
    uint64_t sequence = 1;
    std::array<std::array<float, frames>, 2> input{}, output{};
    const float* in[2]{input[0].data(), input[1].data()};
    float* out[2]{output[0].data(), output[1].data()};
    Rig(uint32_t oldLatency = 0, uint32_t newLatency = 0, uint32_t rate = 48000, uint32_t delay = 3)
        : old(channel(oldLatency, rate)), fresh(channel(newLatency, rate)), oldWorker(old.get(), 1), newWorker(fresh.get(), .5f)
    { if (!graph.prepare(*old, delay, rate)) throw std::runtime_error("valid handoff setup rejected"); }
    bool step(bool drainOld = true, bool drainNew = true, bool alias = false)
    {
        for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < frames; ++i)
            input[c][i] = signal((sequence - 1) * frames + i, c);
        float* aliased[2]{input[0].data(), input[1].data()};
        const bool good = graph.process(in, alias ? aliased : out);
        if (alias) output = input;
        if (good) ++sequence;
        if (drainOld && oldWorker.shared) oldWorker.drain();
        if (drainNew && newWorker.shared) newWorker.drain();
        return good;
    }
    bool warmOld() { bool okay = true; for (int i = 0; i < 20; ++i) okay &= step(); return okay; }
    bool until(Phase phase, uint32_t limit = 2200)
    {
        for (uint32_t i = 0; i < limit; ++i) { if (graph.snapshot().phase == phase) return true; if (!step()) return false; }
        return graph.snapshot().phase == phase;
    }
    bool zero() const { for (const auto& c : output) for (float value : c) if (value != 0) return false; return true; }
    bool expected(float gain, uint32_t latency, uint64_t renderedSequence, uint32_t delay = 3) const
    {
        for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < frames; ++i)
        {
            const uint64_t position = (renderedSequence - 1 - delay) * frames + i;
            const float expected = position < latency ? 0 : signal(position - latency, c) * gain;
            if (!samplesNear(output[c][i], expected)) return false;
        }
        return true;
    }
};
void sharedQueueCases()
{
    constexpr uint32_t rate = 384000, period = 3840, delay = 31;
    constexpr auto plan = aura::planWasapiRenderBuffer(false, period, 8448);
    constexpr auto initial = plan.queue - period;
    Rig r(0, 0, rate, delay);
    bool good = true;
    // The first 12 outputs are ready. The worker pauses before the other
    // three needed by this wake. A full-period submit would fault at 3072.
    for (uint32_t q = 0; q < delay; ++q)
        good &= r.step(q < 12, false) && r.zero();
    check("a partial cursor augments the available output without consuming it",
        good && r.graph.readyPrefix(period, 96) == 12 * frames + 160
        && r.graph.readyPrefix(80, 96) == 80 && r.graph.readyPrefix(period, frames) == 3072
        && acquire(r.old->output.read) == 0 && acquire(r.old->input.write) == delay);
    uint32_t padding = initial;
    for (int wake = 0; wake < 4; ++wake)
    {
        const auto request = plan.writable(padding);
        const auto ready = r.graph.readyPrefix(request, frames);
        const auto count = plan.writablePrefix(padding, ready);
        good &= count == (wake ? 4096u : 3072u) && padding + count >= plan.burst;
        for (uint32_t i = 0; i < count / frames; ++i)
            good &= r.step(false, false) && r.expected(1, 0, r.sequence - 1, delay);
        good &= r.oldWorker.drain();
        padding = padding + count - period;
    }
    check("deep shared queue catches up with every stereo sample in order at the original delay",
        good && r.oldWorker.exactInput && padding == initial && r.graph.acceptedOutputs() == 60
        && !r.graph.activeDeadlineMisses() && !r.graph.activeLateDropped());

    Rig stalled;
    good = stalled.graph.readyPrefix(8192, frames) == 3 * frames;
    for (int i = 0; i < 3; ++i) good &= stalled.step(false, false);
    const auto none = stalled.graph.readyPrefix(period, frames);
    check("one deferred wake leaves a full burst queued and never hides a stalled worker",
        good && none == 0 && plan.writablePrefix(initial, none) == 0
        && plan.writablePrefix(initial - period, none) == plan.burst
        && !stalled.step(false, false) && stalled.graph.stoppedOnActiveDeadline());
    check("ordinary and exclusive buffers request the original span and partial writes keep a full burst",
        aura::planWasapiRenderBuffer(true, 640, 640).writablePrefix(0, 0) == 640
        && aura::planWasapiRenderBuffer(false, 480, 1056).writablePrefix(576, 128) == 480
        && plan.writablePrefix(3072, 1024) == 1024 && plan.writablePrefix(3072, 1023) == plan.burst);
}
void identityCases()
{
    using State = DeadlinePipeline::CallIdentity::State;
    Rig on, off; on.graph.enableIdentity(true); on.graph.enableTiming(true);
    bool same = true, actual = true, priming = true, healthy = true;
    for (uint64_t q = 1; q <= 12; ++q)
    {
        healthy &= on.step() && off.step();
        same &= std::memcmp(on.output.data(), off.output.data(), sizeof(on.output)) == 0;
        const auto id = on.graph.callIdentity();
        actual &= id.called && id.pipeline.called && id.pipeline.inputPublished && id.pipeline.inputSequence == q
            && id.inputRequest == 0 && !id.transition;
        if (q <= 3) priming &= id.pipeline.state == State::priming && !id.pipeline.outputAccepted
            && !id.pipeline.outputSequence && on.zero();
        else actual &= id.pipeline.state == State::accepted && id.pipeline.outputAccepted
            && id.pipeline.outputSequence == q - 3 && id.outputRequest == 0 && on.expected(1, 0, q);
    }
    check("identity graph actual q-delayed ring PCM has separate input and accepted output", healthy && actual && priming);
    check("identity graph trace-off and trace-on steady PCM match exactly", same
        && off.graph.callIdentity().pipeline.state == State::disabled);
    on.graph.clearIdentity();
    check("identity graph skipped SRC process is absent instead of stale acceptance", !on.graph.callIdentity().called
        && on.graph.callIdentity().pipeline.state == State::absent && !on.graph.callIdentity().pipeline.outputAccepted
        && !on.graph.callIdentity().pipeline.inputPublished && !on.graph.callIdentity().pipeline.outputSequence);
    healthy &= on.graph.offer(*on.fresh, 71) && off.graph.offer(*off.fresh, 71);
    bool committedBlend = false, transitionInvalid = true, fadePcm = true;
    for (uint32_t callback = 0; callback < 40 && on.graph.snapshot().phase != Phase::completed; ++callback)
    {
        const auto before = on.graph.snapshot(); const auto q = on.sequence;
        healthy &= on.step(true, true, true) && off.step();
        same &= std::memcmp(on.output.data(), off.output.data(), sizeof(on.output)) == 0;
        const auto id = on.graph.callIdentity(); const auto after = on.graph.snapshot();
        transitionInvalid &= id.called && id.transition && id.pipeline.outputAccepted
            && id.pipeline.inputSequence == q && id.pipeline.outputSequence == q - 3;
        if (!before.committed && after.committed)
        {
            committedBlend = id.inputRequest == 0 && id.outputRequest == 0 && id.outputPhase == Phase::warming
                && id.phaseAfter == Phase::completed && after.request == 71 && after.detached
                && after.commitSequence == q + 1 && on.graph.outputRequest() == 0;
            for (int c = 0; c < 2; ++c) for (uint32_t n = 0; n < frames; ++n)
            {
                const auto weight = expectedFade(n + 1, frames);
                const float wanted = signal((q - 1 - 3) * frames + n, c) * (1 - .5f * weight);
                fadePcm &= samplesNear(on.output[c][n], wanted);
            }
        }
    }
    check("equal latency blends matching stereo source samples in the single commit quantum", healthy && fadePcm && committedBlend);
    check("identity graph every fade or offer is explicitly transition-invalid", transitionInvalid);
    on.oldWorker.shared = off.oldWorker.shared = nullptr; on.old.reset(); off.old.reset();
    const auto stableQ = on.sequence;
    healthy &= on.step() && off.step(); const auto stable = on.graph.callIdentity();
    same &= std::memcmp(on.output.data(), off.output.data(), sizeof(on.output)) == 0;
    check("identity graph detached old mapping is unnecessary for stable NEW provenance", healthy && !stable.transition
        && stable.pipeline.outputAccepted && stable.pipeline.outputSequence == stableQ - 3
        && stable.inputRequest == 71 && stable.outputRequest == 71 && on.graph.outputRequest() == 71 && on.expected(.5f, 0, stableQ));
    healthy &= on.graph.acknowledge() && off.graph.acknowledge();
    auto thirdOn = channel(), thirdOff = channel(); Worker workerOn(thirdOn.get(), .75f), workerOff(thirdOff.get(), .75f);
    healthy &= on.graph.offer(*thirdOn, 72) && off.graph.offer(*thirdOff, 72);
    bool reofferOrigin = false, secondCommit = false;
    for (uint32_t callback = 0; callback < 40 && on.graph.snapshot().phase != Phase::completed; ++callback)
    {
        const auto before = on.graph.snapshot(); const auto q = on.sequence;
        healthy &= on.step() && off.step() && workerOn.drain() && workerOff.drain();
        same &= std::memcmp(on.output.data(), off.output.data(), sizeof(on.output)) == 0;
        const auto id = on.graph.callIdentity(); const auto after = on.graph.snapshot();
        if (after.phase == Phase::warming && !after.committed)
            reofferOrigin |= id.inputRequest == 71 && id.outputRequest == 71 && id.transition
                && id.pipeline.inputSequence == q && id.pipeline.outputSequence == q - 3 && on.expected(.5f, 0, q);
        if (!before.committed && after.committed)
            secondCommit = id.outputRequest == 0 && id.inputRequest == 71 && id.outputPhase == Phase::warming && id.transition;
    }
    const auto afterSecond = on.sequence;
    healthy &= on.step() && off.step();
    const bool secondNew = on.graph.callIdentity().inputRequest == 72
        && on.graph.callIdentity().outputRequest == 72 && on.graph.outputRequest() == 72
        && on.expected(.75f, 0, afterSecond);
    same &= std::memcmp(on.output.data(), off.output.data(), sizeof(on.output)) == 0;
    check("identity graph prior origin survives acknowledgement and later candidate offer", healthy && reofferOrigin && secondCommit && secondNew);
    check("identity graph trace-off and trace-on handoff PCM match exactly", same && off.graph.callIdentity().pipeline.state == State::disabled);
    on.graph.abort(on.out); off.graph.abort(off.out); const auto aborted = on.graph.callIdentity();
    const bool failed = !on.step() && !off.step(); const auto fault = on.graph.callIdentity();
    check("identity graph abort and latched fault cannot inherit accepted output", failed && !aborted.called
        && aborted.pipeline.state == State::faulted && !aborted.pipeline.outputAccepted && !aborted.pipeline.inputPublished
        && fault.called && fault.pipeline.state == State::faulted && !fault.pipeline.outputAccepted
        && !fault.pipeline.inputPublished && !fault.pipeline.outputSequence);
    Rig silence(0, 257), untraced(0, 257); silence.graph.enableIdentity(true);
    bool quietHealthy = silence.warmOld() && untraced.warmOld()
        && silence.graph.offer(*silence.fresh, 73) && untraced.graph.offer(*untraced.fresh, 73);
    bool silenceInvalid = false, partialInvalid = false, traceIndependent = true;
    for (uint32_t callback = 0; callback < 40 && silence.graph.snapshot().phase != Phase::completed; ++callback)
    {
        quietHealthy &= silence.step() && untraced.step(); const auto id = silence.graph.callIdentity();
        traceIndependent &= std::memcmp(silence.output.data(), untraced.output.data(), sizeof(silence.output)) == 0;
        if (id.outputPhase == Phase::silent)
        {
            const bool transitionOnly = id.transition && id.pipeline.outputAccepted && id.outputRequest == 73
                && silence.graph.outputRequest() == 0;
            silenceInvalid |= transitionOnly && silence.zero();
            partialInvalid |= transitionOnly && !silence.zero();
        }
    }
    check("identity graph synthetic latency silence is explicitly transition-invalid despite ring acceptance", quietHealthy && silenceInvalid);
    check("partial silence and fade-in retain the same PCM with or without tracing", quietHealthy && partialInvalid && traceIndependent);
    Rig rejected; rejected.graph.enableIdentity(true); bool rejectReady = rejected.warmOld();
    rejected.newWorker.defect = Defect::flags; rejectReady &= rejected.graph.offer(*rejected.fresh, 74);
    rejectReady &= rejected.until(Phase::rejected, 20); const auto rejectedId = rejected.graph.callIdentity();
    const auto rejectQ = rejected.sequence; rejectReady &= rejected.step(); const auto afterReject = rejected.graph.callIdentity();
    check("identity graph rejected candidate never replaces actual old accepted provenance", rejectReady
        && rejectedId.outputRequest == 0 && rejectedId.pipeline.outputAccepted && rejectedId.transition
        && afterReject.outputRequest == 0 && afterReject.pipeline.outputSequence == rejectQ - 3
        && !afterReject.transition && rejected.expected(1, 0, rejectQ));
}
void transition(uint32_t oldLatency, uint32_t newLatency, uint32_t rate, const std::string& label)
{
    Rig r(oldLatency, newLatency, rate); r.graph.enableIdentity(true);
    const auto plannedSilence = newLatency > oldLatency ? newLatency - oldLatency : 0;
    const uint32_t fade = ((rate + 99) / 100 + frames - 1) / frames * frames;
    check(label + " old real history runs", r.warmOld() && r.expected(1, oldLatency, r.sequence - 1));
    check(label + " fresh candidate offered with exact planned silence",
        r.graph.offer(*r.fresh, 1) && r.graph.snapshot().silenceFrames == plannedSilence);
    check(label + " duplicate concurrent offer refused", !r.graph.offer(*r.fresh, 2) && !r.graph.acknowledge());
    uint32_t silentSamples = 0, oldFadeQuanta = 0, candidateQuanta = 0;
    bool healthy = true, boundary = false, history = false, tagged = false, silentUntagged = true;
    bool exactCandidate = true, monotonicAccepted = true; uint64_t previousAccepted = r.graph.acceptedOutputs();
    for (uint32_t callback = 0; callback < 2200 && r.graph.snapshot().phase != Phase::completed; ++callback)
    {
        const auto before = r.graph.snapshot(); const auto current = r.sequence, acceptedBefore = previousAccepted;
        healthy &= r.step(true, true, callback % 2 == 0);
        const auto after = r.graph.snapshot();
        if (before.phase == Phase::fadingOut || after.phase == Phase::fadingOut) ++oldFadeQuanta;
        monotonicAccepted &= r.graph.acceptedOutputs() >= previousAccepted; previousAccepted = r.graph.acceptedOutputs();
        if (after.phase == Phase::fadingOut)
            history |= after.acceptedCandidate >= (uint64_t(newLatency) + frames - 1) / frames + 1;
        if (!before.committed && after.committed)
            boundary = after.commitSequence == current + 1 && after.detached && r.output[0][frames - 1] == 0 && r.graph.outputRequest() == 0;
        if (before.phase == Phase::silent || before.phase == Phase::fadingIn)
        {
            ++candidateQuanta;
            const auto identity = r.graph.callIdentity();
            if (before.phase == Phase::silent)
                silentUntagged &= !r.graph.outputRequest() && identity.outputPhase == Phase::silent
                    && identity.transition && identity.pipeline.outputAccepted && identity.outputRequest == 1;
            else tagged |= r.graph.outputRequest() == 1 && r.graph.acceptedOutputs() > acceptedBefore;
            for (uint32_t i = 0; i < frames; ++i)
            {
                const auto elapsed = (current - before.commitSequence) * frames + i;
                if (elapsed < plannedSilence)
                {
                    ++silentSamples;
                    exactCandidate &= r.output[0][i] == 0 && r.output[1][i] == 0;
                    continue;
                }
                const auto source = (current - 1 - 3) * frames + i - newLatency;
                const auto ramp = std::min<uint64_t>(elapsed - plannedSilence + 1, fade);
                const auto gain = expectedFade(ramp, fade);
                for (int c = 0; c < 2; ++c)
                    exactCandidate &= samplesNear(r.output[c][i], signal(source, c) * .5f * gain);
            }
        }
        if (!healthy) break;
    }
    const auto receipt = r.graph.snapshot();
    check(label + " exact accepted candidate history precedes fade", history);
    check(label + " zero boundary commits only after OLD output", boundary);
    check(label + " callback budget still covers both fades and the silence",
        oldFadeQuanta == fade / frames && candidateQuanta == (plannedSilence + fade + frames - 1) / frames);
    check(label + " exact latency-increase silence stays out of submission tickets",
        silentSamples == plannedSilence && receipt.silenceFrames == plannedSilence && silentUntagged);
    check(label + " new stereo PCM follows the exact sample timeline and capped fade", exactCandidate && tagged);
    check(label + " transition finishes without deadline fault", healthy && receipt.phase == Phase::completed && receipt.committed && receipt.detached && r.graph.activeHealthy());
    check(label + " original fanout data and global sequences are unchanged", r.oldWorker.exactInput && r.newWorker.exactInput
        && r.newWorker.first == receipt.firstSequence && r.newWorker.first > 1);
    check(label + " aggregate accepted outputs stay monotonic", monotonicAccepted && r.graph.deadlineMisses() == 0);
    bool isolated = receipt.phase == Phase::completed && receipt.committed && receipt.detached;
    if (isolated)
    {
        r.oldWorker.shared = nullptr; std::memset(r.old.get(), 0xA5, sizeof(Shared)); r.old.reset();
        for (int i = 0; i < 20; ++i) isolated &= r.step() && r.expected(.5f, newLatency, r.sequence - 1);
    }
    check(label + " detached old mapping can be poisoned and deleted immediately", isolated);
    check(label + " terminal completed acknowledges once", r.graph.acknowledge() && !r.graph.acknowledge());
    check(label + " duplicate acknowledged request ID cannot be replayed", !r.graph.offer(*channel(0, rate), 1));
}
void coverageGate(uint32_t coverage, uint64_t required, HistoryKind kind, const std::string& label)
{
    Rig r; const bool oldReady = r.warmOld();
    historyContract(*r.fresh, kind, coverage);
    // A finite dependency can exceed visible PDC. This fake node really keeps
    // that input history; the unknown case remains a controlled cold start.
    const uint32_t dependency = kind == HistoryKind::finite ? coverage : 0;
    r.newWorker.latency = dependency; r.newWorker.history.assign(size_t(dependency) * 2, 0.0f);
    const bool offered = r.graph.offer(*r.fresh, 1); const auto initial = r.graph.snapshot();
    const auto matches = [&](const GraphHandoff::Snapshot& receipt)
    {
        return receipt.historyKind == kind && receipt.historySamples == (kind == HistoryKind::finite ? coverage : 0)
            && receipt.warmupCoverageSamples == coverage && receipt.warmupRequiredQuanta == required;
    };
    check(label + " offered receipt freezes history independently of zero PDC", oldReady && offered && matches(initial)
        && initial.phase == Phase::offered && initial.newLatency == 0 && !initial.firstSequence && !initial.acceptedCandidate);
    bool queriesCold = true;
    for (int i = 0; i < 64; ++i)
    {
        const auto receipt = r.graph.snapshot();
        queriesCold &= receipt.phase == Phase::offered && !receipt.acceptedCandidate && matches(receipt);
    }
    check(label + " ready and repeated status observations cannot warm candidate", queriesCold && !r.newWorker.processed
        && acquire(r.fresh->ready) == 1 && acquire(r.fresh->input.write) == 0 && acquire(r.fresh->output.write) == 0);
    bool sentOnly = true;
    for (int i = 0; i < 3; ++i)
    {
        sentOnly &= r.step(); const auto receipt = r.graph.snapshot();
        sentOnly &= receipt.phase == Phase::warming && !receipt.acceptedCandidate && matches(receipt)
            && r.expected(1, 0, r.sequence - 1) && r.graph.outputRequest() == 0;
    }
    check(label + " sent and queued future outputs do not count as accepted history", sentOnly && r.newWorker.processed == 3
        && acquire(r.fresh->input.write) == 3 && acquire(r.fresh->output.write) - acquire(r.fresh->output.read) == 3);
    bool boundary = true, agedInput = false;
    for (uint64_t accepted = 1; accepted <= required; ++accepted)
    {
        const auto head = r.fresh->output.packets[acquire(r.fresh->output.read) & (capacity - 1)];
        const auto current = r.sequence;
        boundary &= r.step(); const auto receipt = r.graph.snapshot();
        boundary &= receipt.acceptedCandidate == accepted && matches(receipt);
        if (accepted < required)
            boundary &= !receipt.committed && !receipt.detached && receipt.phase == Phase::warming
                && r.expected(1, 0, r.sequence - 1) && r.graph.outputRequest() == 0;
        else
        {
            const auto source = (current - 1 - 3) * frames;
            boundary &= receipt.phase == Phase::completed && receipt.committed && receipt.detached && r.graph.outputRequest() == 0
                && samplesNear(r.output[0][0], std::lerp(signal(source, 0), signal(source - dependency, 0) * .5f, expectedFade(1, frames)));
            agedInput = head.sequence == receipt.firstSequence + required - 1
                && (required - 1) * frames >= coverage
                && samplesNear(head.audio[0][0], signal((head.sequence - 1) * frames - dependency, 0) * .5f);
        }
    }
    check(label + " exactly the Kth actual accepted output blends and commits", boundary && agedInput);
    const bool completed = r.until(Phase::completed, 8); const auto receipt = r.graph.snapshot();
    const bool completeReceipt = completed && matches(receipt) && receipt.committed && receipt.detached && r.graph.activeHealthy();
    // Completion is published after the final fade-in quantum, whose earlier
    // samples still ramp. Verify unit gain on the next actual complete quantum.
    check(label + " selected output retains the declared history class and controlled worker data", completeReceipt
        && r.step() && r.expected(.5f, dependency, r.sequence - 1));
}
void preparedContractCases()
{
    auto invalid = [](const std::string& label, auto mutate)
    {
        auto active = channel(); mutate(*active); GraphHandoff graph;
        const bool initialRejected = !graph.prepare(*active, 3, 48000);
        auto good = channel(); const bool prepared = graph.prepare(*good, 3, 48000);
        auto candidate = channel(); mutate(*candidate);
        const bool offerRejected = !graph.offer(*candidate, 1);
        check(label, initialRejected && prepared && offerRejected && graph.snapshot().phase == Phase::idle
            && acquire(candidate->input.write) == 0 && acquire(candidate->output.read) == 0);
    };
    invalid("v4 with unchanged Shared size is refused for active and candidate", [](auto& s) { s.protocol = 4; });
    invalid("v5 with current Shared size is refused for active and candidate", [](auto& s) { s.protocol = 5; });
    invalid("unprepared history cannot advertise ready active or candidate", [](auto& s) { s.historyKind = HistoryKind::unprepared; });
    invalid("unknown numeric history enum is refused before audio", [](auto& s) { s.historyKind = static_cast<HistoryKind>(3); });
    invalid("finite history must equal its coverage", [](auto& s) { s.historySamples = 1; });
    invalid("unknown history must publish zero exact history", [](auto& s) { s.historyKind = HistoryKind::unknown; s.historySamples = 1; });
    invalid("prepared coverage cannot be below visible PDC", [](auto& s) { s.latencySamples = 1; });
    invalid("coverage above mixed graph cap is refused", [](auto& s) { historyContract(s, HistoryKind::finite, maximumWarmupCoverage + 1); });
    invalid("overflowing coverage is rejected before calculating K", [](auto& s) { historyContract(s, HistoryKind::finite, UINT64_MAX); });
    {
        auto active = channel(GraphHandoff::maximumLatency); historyContract(*active, HistoryKind::finite, maximumWarmupCoverage);
        auto candidate = channel(GraphHandoff::maximumLatency); historyContract(*candidate, HistoryKind::unknown, maximumWarmupCoverage);
        GraphHandoff graph; const bool prepared = graph.prepare(*active, 3, 48000); const bool offered = graph.offer(*candidate, 1);
        const auto receipt = graph.snapshot();
        check("maximum latency and mixed coverage are accepted with bounded K", prepared && offered && receipt.historyKind == HistoryKind::unknown
            && receipt.historySamples == 0 && receipt.warmupCoverageSamples == maximumWarmupCoverage && receipt.warmupRequiredQuanta == 10257);
    }
    auto changedCandidate = [](const std::string& label, Phase stage, auto mutate, uint32_t initialCoverage = 0)
    {
        const auto newLatency = stage == Phase::fadingOut ? 1u : 0u;
        initialCoverage = std::max(initialCoverage, newLatency);
        Rig r(0, newLatency); historyContract(*r.fresh, HistoryKind::finite, initialCoverage);
        r.newWorker.latency = initialCoverage; r.newWorker.history.assign(size_t(initialCoverage) * 2, 0.0f);
        const bool oldReady = r.warmOld(), offered = r.graph.offer(*r.fresh, 1);
        bool reached = true;
        if (stage == Phase::warming) reached = r.step();
        else if (stage == Phase::fadingOut) reached = r.until(Phase::fadingOut, 12);
        const auto before = r.graph.snapshot(); mutate(*r.fresh);
        const bool changedButValid = validPreparedContract(preparedContract(*r.fresh));
        const bool rejected = r.until(Phase::rejected, 8); const auto receipt = r.graph.snapshot();
        check(label, oldReady && offered && reached && before.phase == stage && changedButValid && rejected && receipt.detached
            && !receipt.committed && receipt.error && receipt.historyKind == before.historyKind
            && receipt.historySamples == before.historySamples && receipt.warmupCoverageSamples == before.warmupCoverageSamples
            && receipt.warmupRequiredQuanta == before.warmupRequiredQuanta && r.graph.activeHealthy() && r.step()
            && r.expected(1, 0, r.sequence - 1) && r.graph.outputRequest() == 0
            && (stage != Phase::offered || acquire(r.fresh->input.write) == 0));
    };
    changedCandidate("valid contract changed after offer is refused before first fanout", Phase::offered,
        [](auto& s) { historyContract(s, HistoryKind::finite, 257); });
    changedCandidate("valid history class changed during warming rejects only candidate", Phase::warming,
        [](auto& s) { historyContract(s, HistoryKind::unknown, 0); });
    changedCandidate("valid finite history reduction cannot shorten the frozen warming budget", Phase::warming,
        [](auto& s) { historyContract(s, HistoryKind::finite, 0); }, 1025);
    changedCandidate("valid PDC change during warming cannot change immutable contract", Phase::warming,
        [](auto& s) { s.latencySamples = 1; historyContract(s, HistoryKind::finite, 1); });
    changedCandidate("history mutation during fade detaches candidate and restores old gain", Phase::fadingOut,
        [](auto& s) { historyContract(s, HistoryKind::unknown, s.latencySamples); });
    {
        Rig r; const bool oldReady = r.warmOld(); const auto last = r.output[0][frames - 1];
        historyContract(*r.old, HistoryKind::finite, 257);
        check("valid active history mutation is sticky route fault", oldReady && validPreparedContract(preparedContract(*r.old))
            && !r.graph.activeHealthy() && !r.step() && r.graph.snapshot().phase == Phase::faulted
            && samplesNear(r.output[0][0], last * 63 / 64) && !r.graph.acknowledge() && !r.graph.outputRequest());
    }
    {
        Rig r; const bool oldReady = r.warmOld(), offered = r.graph.offer(*r.fresh, 1), completed = r.until(Phase::completed, 32);
        const auto last = r.output[0][frames - 1]; historyContract(*r.fresh, HistoryKind::unknown, 0);
        check("committed candidate retains its immutable prepared contract as active", oldReady && offered && completed
            && validPreparedContract(preparedContract(*r.fresh)) && !r.graph.activeHealthy() && !r.step()
            && r.graph.snapshot().phase == Phase::faulted && r.graph.snapshot().committed && r.graph.snapshot().detached
            && samplesNear(r.output[0][0], last * 63 / 64) && !r.graph.outputRequest());
    }
}
}
int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) return 2;
    try
    {
        identityCases();
#if !defined(AURA_PIPELINE_IDENTITY_ONLY)
        sharedQueueCases();
        {
            auto shared = channel(); DeadlinePipeline p;
            check("nonzero global first sequence starts with q silent callbacks", p.prepare(*shared, 3, 1000));
            std::array<float, frames> input{}, output{}; input.fill(.25f);
            const float* in[2]{input.data(), input.data()}; float* out[2]{output.data(), output.data()}; bool exact = true;
            for (uint64_t i = 0; i < 8; ++i)
            {
                exact &= p.process(in, out) && p.acceptedOutputs() == (i < 3 ? 0 : i - 2) && output[0] == (i < 3 ? 0 : .25f);
                Packet packet; exact &= pop(shared->input, packet) && packet.sequence == 1000 + i && push(shared->output, packet);
            }
            check("deadline warmup counts elapsed quanta rather than sequence magnitude", exact);
            check("deadline first sequence rejects zero and overflowing reserve", !p.prepare(*shared, 3, 0) && !p.prepare(*shared, 3, UINT64_MAX));
        }
        {
            Rig r(257, 257); r.newWorker.gain = 1;
            bool unity = r.warmOld() && r.graph.offer(*r.fresh, 1);
            for (int i = 0; i < 24 && r.graph.snapshot().phase != Phase::completed; ++i)
            {
                const auto q = r.sequence;
                unity &= r.step(true, true, i % 2 == 0) && r.expected(1, 257, q);
            }
            const auto receipt = r.graph.snapshot();
            check("identical equal-latency graphs keep unity across the entire handoff", unity && receipt.committed
                && receipt.detached && receipt.silenceFrames == 0 && r.graph.deadlineMisses() == 0);
        }
        {
            Rig r;
            auto& slot = r.old->input.packets[0].audio;
            slot[0].fill(-0.0f);
            slot[1].fill(0.125f);
            slot[1][frames - 1] = std::numeric_limits<float>::denorm_min();
            const decltype(r.input) expected{slot[1], slot[0]};
            const float* reversed[2]{slot[1].data(), slot[0].data()};
            Packet original, candidate;
            check("both workers receive the same original PCM when the first ring publication aliases input",
                r.graph.offer(*r.fresh, 1) && r.graph.process(reversed, r.out)
                && pop(r.old->input, original) && pop(r.fresh->input, candidate)
                && original.sequence == 1 && candidate.sequence == 1 && original.count == frames && candidate.count == frames
                && !original.flags && !candidate.flags && !std::memcmp(&original.audio, &expected, sizeof(expected))
                && !std::memcmp(&candidate.audio, &expected, sizeof(expected)));
        }
        {
            Rig r;
            const bool warm = r.warmOld();
            const auto last = r.output[1][frames - 1];
            const auto previousWrite = acquire(r.old->input.write);
            r.input[1][frames - 1] = std::numeric_limits<float>::infinity();
            check("a nonfinite final sample faults before publishing to either worker and retains the output ramp",
                warm && r.graph.offer(*r.fresh, 1) && !r.graph.process(r.in, r.out)
                && r.graph.snapshot().error == ERROR_INVALID_DATA && acquire(r.old->input.write) == previousWrite
                && acquire(r.fresh->input.write) == 0 && samplesNear(r.output[1][0], last * 63 / 64));
        }
        transition(0, 1, 44100, "one-frame latency increase");
        transition(0, 114, 44100, "oversampling latency increase");
        transition(0, 255, 44100, "latency increase just below one quantum");
        transition(0, 256, 44100, "latency increase of one quantum");
        transition(0, 257, 44100, "latency increase just above one quantum");
        transition(64, 700, 48000, "higher nonquantized latency");
        transition(768, 64, 44100, "lower latency source-time cut");
        transition(0, 512, 96000, "96k fade duration");
        transition(0, 512, 88200, "88.2k fade duration");
        transition(0, 512, 176400, "176.4k fade duration");
        transition(0, 512, 192000, "192k fade duration");
        {
            Rig r(0, 114); r.graph.enableIdentity(true);
            const bool committed = r.warmOld() && r.graph.offer(*r.fresh, 1) && r.until(Phase::silent, 32);
            Packet missed;
            const bool withheld = pop(r.fresh->output, missed);
            check("an active deadline failure in the partial silence block emits no generation ticket",
                committed && withheld && !r.step() && r.graph.stoppedOnActiveDeadline()
                && r.graph.snapshot().phase == Phase::faulted && !r.graph.outputRequest()
                && !r.graph.callIdentity().pipeline.outputAccepted);
        }
        {
            Rig r; check("valid burst reserve remains fixed", r.graph.acceptsBurst(768) && !r.graph.acceptsBurst(769) && !r.graph.acceptsBurst(0));
            auto malformed = [&](const std::string& label, auto mutate)
            { auto fresh = channel(); mutate(*fresh); check(label, !r.graph.offer(*fresh, 1) && r.graph.snapshot().phase == Phase::idle); };
            malformed("candidate protocol mismatch refused before publication", [](auto& s) { --s.protocol; });
            malformed("candidate header size mismatch refused", [](auto& s) { --s.bytes; });
            malformed("candidate declared rate mismatch refused", [](auto& s) { s.sampleRate = 96000; });
            malformed("candidate prepared rate mismatch refused", [](auto& s) { s.preparedSampleRate = 44100; });
            malformed("candidate owner identity mismatch refused", [](auto& s) { ++s.ownerPid; });
            malformed("candidate latency above lane plus master cap refused", [](auto& s) { s.latencySamples = GraphHandoff::maximumLatency + 1; });
            malformed("candidate ready alone cannot override nonfresh input ring", [](auto& s) { InterlockedExchange(&s.input.write, 1); });
            malformed("candidate consumed old ring cannot form a new epoch", [](auto& s) { InterlockedExchange(&s.output.read, 1); InterlockedExchange(&s.output.write, 1); });
            malformed("candidate active audio operation refused", [](auto& s) { InterlockedExchange(&s.active, 1); });
            check("active mapping cannot be offered as its own candidate", !r.graph.offer(*r.old, 1));
            check("zero graph request refused", !r.graph.offer(*r.fresh, 0));
        }
        for (auto defect : {Defect::drop, Defect::future, Defect::shortPacket, Defect::flags, Defect::nan, Defect::lateOnly})
        {
            Rig r; r.warmOld(); r.newWorker.defect = defect; const bool offered = r.graph.offer(*r.fresh, 1);
            const bool rejected = offered && r.until(Phase::rejected, 16); const auto receipt = r.graph.snapshot();
            check("candidate output defect " + std::to_string(int(defect)) + " rejects without old route fault", rejected && receipt.detached
                && !receipt.committed && receipt.error && r.graph.activeHealthy() && r.graph.outputRequest() == 0
                && !r.graph.stoppedOnActiveDeadline());
            const bool detached = receipt.detached && !receipt.committed;
            if (detached) { r.newWorker.shared = nullptr; r.fresh.reset(); }
            check("rejected candidate defect " + std::to_string(int(defect)) + " has no future memory access", detached && r.step() && r.expected(1, 0, r.sequence - 1));
            if (defect == Defect::drop)
                check("candidate misses leave current playback counters empty", r.graph.candidateDeadlineMisses() > 0
                    && r.graph.activeDeadlineMisses() == 0 && r.graph.activeLateDropped() == 0);
        }
        {
            Rig r; r.warmOld(); r.newWorker.defect = Defect::lateThenExact; r.graph.offer(*r.fresh, 1);
            check("late candidates are dropped while exact current output can complete", r.until(Phase::completed, 40)
                && r.graph.candidateLateDropped() > 0 && r.graph.activeLateDropped() == 0 && r.graph.deadlineMisses() == 0);
        }
        {
            Rig r;
            const bool warm = r.warmOld();
            r.oldWorker.defect = Defect::drop;
            const bool queued = r.step() && r.step() && r.step();
            check("missing active output identifies the deadline that stopped the route",
                warm && queued && !r.step() && r.graph.stoppedOnActiveDeadline()
                && r.graph.activeDeadlineMisses() == 1 && r.graph.candidateDeadlineMisses() == 0);
        }
        {
            Rig r; r.warmOld(); r.graph.offer(*r.fresh, 1); r.graph.cancel(ERROR_CANCELLED);
            check("cancel offered candidate detaches without consuming its ring", r.step() && r.graph.snapshot().phase == Phase::rejected
                && r.graph.snapshot().detached && acquire(r.fresh->input.write) == 0 && !r.graph.snapshot().committed);
            check("rejected offer acknowledges before next offer", r.graph.acknowledge());
            auto second = channel(); Worker worker(second.get(), .75f);
            check("second fresh offer starts a new request", r.graph.offer(*second, 2));
            bool okay = true; for (int i = 0; i < 24 && r.graph.snapshot().phase != Phase::completed; ++i) { okay &= r.step(); okay &= worker.drain(); }
            check("repeated offers preserve next global sequence and cleanup boundary", okay && r.graph.snapshot().phase == Phase::completed
                && r.graph.snapshot().request == 2 && r.graph.snapshot().firstSequence > 20 && worker.exactInput);
        }
        {
            Rig r; r.warmOld(); r.graph.offer(*r.fresh, 1); r.step(); r.graph.cancel(ERROR_TIMEOUT);
            check("warming cancellation retains a healthy old graph", r.until(Phase::rejected, 8) && r.graph.snapshot().error == ERROR_TIMEOUT && r.graph.activeHealthy());
        }
        {
            Rig r(0, 257); r.warmOld(); r.graph.offer(*r.fresh, 1); r.until(Phase::fadingOut, 12);
            const float previous = r.output[0][frames - 1]; r.graph.cancel(ERROR_CANCELLED);
            check("mid-fade cancellation detaches candidate and enters explicit restoring", r.step() && r.graph.snapshot().phase == Phase::restoring
                && r.graph.snapshot().detached && !r.graph.snapshot().committed && !r.graph.acknowledge());
            const auto source = signal((r.sequence - 2 - 3) * frames, 0);
            const float restoredGain = r.output[0][0] / source;
            const auto previousSource = signal((r.sequence - 3 - 3) * frames + frames - 1, 0);
            check("old gain restoration starts continuously from prior faded gain", std::abs(restoredGain - previous / previousSource) < .002f);
            const auto receipt = r.graph.snapshot(); const bool detached = receipt.detached && !receipt.committed;
            if (detached) { r.newWorker.shared = nullptr; r.fresh.reset(); }
            check("restoring can continue after rejected mapping deletion", detached && r.until(Phase::rejected, 8) && r.step() && r.expected(1, 0, r.sequence - 1));
        }
        {
            Rig r(0, 257); r.warmOld(); r.graph.offer(*r.fresh, 1); r.until(Phase::fadingOut, 12);
            // Corrupt the exact queued output due on the next callback, not a
            // newly produced packet which will become due q callbacks later.
            const auto head = acquire(r.fresh->output.read);
            r.fresh->output.packets[head & (capacity - 1)].flags = 1;
            check("candidate fault during fade restores old graph", r.until(Phase::rejected, 16) && !r.graph.snapshot().committed && r.graph.activeHealthy());
        }
        {
            Rig r; r.warmOld(); r.graph.offer(*r.fresh, 1); r.step();
            Packet packet; packet.count = frames; packet.sequence = 1;
            while (push(r.fresh->input, packet)) {}
            check("full candidate input never blocks and rejects only candidate", r.step(false, false) && r.graph.snapshot().phase == Phase::rejected && r.graph.activeHealthy());
        }
        {
            Rig r(0, 257); r.warmOld(); r.graph.offer(*r.fresh, 1); r.until(Phase::fadingOut, 12);
            const float actualLast = r.output[0][frames - 1]; r.graph.abort(r.out);
            check("abort ramp starts from actual faded output rather than raw pipe", r.graph.snapshot().phase == Phase::faulted
                && samplesNear(r.output[0][0], actualLast * 63 / 64) && r.output[0][63] == 0 && r.graph.outputRequest() == 0);
            check("fault is latched and cannot acknowledge or resume", !r.graph.acknowledge() && !r.step() && r.zero() && !r.graph.activeHealthy());
        }
        {
            Rig r(0, 257); r.warmOld(); r.graph.offer(*r.fresh, 1); r.until(Phase::fadingOut, 12);
            const float actualLast = r.output[0][frames - 1]; InterlockedExchange(&r.old->ready, 2);
            check("old failure before commit faults from final scaled output", !r.step() && r.graph.snapshot().phase == Phase::faulted
                && !r.graph.snapshot().committed && samplesNear(r.output[0][0], actualLast * 63 / 64));
        }
        {
            Rig r; r.warmOld(); r.graph.offer(*r.fresh, 1); r.until(Phase::completed, 32); r.graph.cancel(ERROR_CANCELLED);
            check("postcommit cancellation never rolls back new graph", r.step() && r.graph.snapshot().committed && r.expected(.5f, 0, r.sequence - 1));
            const float actualLast = r.output[0][frames - 1]; InterlockedExchange(&r.fresh->ready, 2);
            check("postcommit new failure faults without reviving old graph", !r.step() && r.graph.snapshot().phase == Phase::faulted
                && r.graph.snapshot().committed && samplesNear(r.output[0][0], actualLast * 63 / 64) && r.graph.outputRequest() == 0);
        }
        {
            Rig r(0, 257); r.warmOld(); r.graph.offer(*r.fresh, 1);
            std::atomic<bool> atFade{false}, release{false}; bool healthy = true;
            std::thread render([&]
            {
                for (int i = 0; i < 32; ++i)
                {
                    healthy &= r.step();
                    if (r.graph.snapshot().phase == Phase::fadingOut && !atFade.exchange(true))
                        while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
                    if (r.graph.snapshot().phase == Phase::rejected) break;
                }
            });
            const auto deadline = GetTickCount64() + 2000;
            while (!atFade.load(std::memory_order_acquire) && GetTickCount64() < deadline) std::this_thread::yield();
            const bool witnessed = atFade.load(); r.graph.cancel(ERROR_CANCELLED); release.store(true, std::memory_order_release); render.join();
            const auto receipt = r.graph.snapshot();
            check("control cancel and coherent snapshot cross real render-thread handoff", witnessed && healthy && receipt.request == 1
                && receipt.phase == Phase::rejected && receipt.detached && !receipt.committed && receipt.error == ERROR_CANCELLED);
        }
        coverageGate(0, 1, HistoryKind::finite, "finite zero history");
        coverageGate(1, 2, HistoryKind::finite, "finite single-sample history");
        coverageGate(256, 2, HistoryKind::finite, "finite quantum-aligned history");
        coverageGate(257, 3, HistoryKind::finite, "finite unaligned history");
        coverageGate(1025, 6, HistoryKind::finite, "finite history longer than PDC");
        coverageGate(1025, 6, HistoryKind::unknown, "unknown approximate cold start");
        preparedContractCases();
#endif
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; check("graph handoff setup or exception gap", false); }
    int failed = 0;
    std::ofstream file(std::filesystem::path(argv[1]), std::ios::binary);
    file << "{\"suite\":\"graph handoff contract\",\"hardwareOpened\":false,\"count\":" << results.size() << ",\"cases\":[";
    for (size_t i = 0; i < results.size(); ++i)
    {
        const auto& result = results[i]; failed += !result.passed;
        file << (i ? "," : "") << "{\"name\":\"" << result.name << "\",\"passed\":" << (result.passed ? "true" : "false") << '}';
        if (!result.passed) std::cerr << "FAIL " << result.name << '\n';
    }
    file << "],\"failed\":" << failed << "}";
    std::cout << results.size() << " checks, " << failed << " failed\n";
    return failed || !file ? 1 : 0;
}
