#pragma once
#include "SharedTransport.h"
#include "WorkerInputReady.h"
#include "DeadlineTiming.h"
#include <algorithm>
#include <cmath>

namespace aura::transport
{
// One render-thread owner; the graph worker owns the opposite ends of the rings.
// A fixed number of quanta is reserved for IPC. No waiting, allocation or retry.
class DeadlinePipeline
{
public:
    // Render-owner observation of ONE process call, independent of timing/QPC.
    // Published input is not the older output returned by the deadline ring.
    // No member is a playback/submission receipt. Clear before an outer call
    // which may skip process (for example SRC priming); otherwise the last
    // completed observation remains available to its render owner.
    struct CallIdentity
    {
        enum class State : uint32_t { disabled, absent, priming, accepted, faulted, detached };
        State state = State::disabled;
        bool called = false, inputPublished = false, outputAccepted = false;
        uint64_t inputSequence = 0, outputSequence = 0;
    };
    bool prepare(Shared& channel, uint32_t reservedQuanta = 3, uint64_t firstSequence = 1,
                 HANDLE readyEvent = nullptr) noexcept
    {
        if (reservedQuanta == 0 || reservedQuanta >= capacity / 2 || !firstSequence
            || firstSequence > UINT64_MAX - reservedQuanta) return false;
        shared = &channel; inputReady = readyEvent;
        delay = reservedQuanta; first = next = firstSequence; dropped = misses = 0;
        accepted = 0;
        failed = false; last[0] = last[1] = 0;
        timingEnabled = false; firstMiss = {}; lastInputSequence = 0; lastInputPushQpc = 0;
        identityEnabled = detached = false; clearIdentity();
        return true;
    }
    bool process(const float* const input[2], float* const output[2]) noexcept
    {
        if (!beginProcess(output)) return false;
        if (!input || !output || !input[0] || !input[1] || !output[0] || !output[1])
        { failed = true; if (identityEnabled) identity.state = CallIdentity::State::faulted; clear(output); return false; }
        if (next == UINT64_MAX) return fail(output); // Never wrap into a new worker epoch.
        Packet packet;
        for (uint32_t i = 0; i < frames; ++i)
            for (int c = 0; c < 2; ++c)
            {
                if (!std::isfinite(input[c][i])) return fail(output);
                packet.audio[c][i] = input[c][i];
            }
        return submitAndReceive(packet, output);
    }
private:
    friend class GraphHandoff;
    // Render owner only. The producer can add output after this snapshot,
    // but only this consumer can remove it. Never pop or advance a sequence
    // here. Normal submission still verifies each packet, flag and sample.
    uint32_t availableFrames() const noexcept
    {
        const uint64_t published = next - first;
        const auto priming = published < delay ? delay - uint32_t(published) : 0u;
        const auto read = acquire(shared->output.read);
        const auto ready = acquire(shared->output.write) - read;
        // A malformed ring must go through the existing fault path.
        if (ready > capacity) return UINT32_MAX;
        return (priming + ready) * frames;
    }
    // GraphHandoff owns this already validated snapshot through both submits.
    // Only its header is reused here; the worker sees a separate ring copy.
    bool processValidatedInput(Packet& input, float* const output[2]) noexcept
    {
        if (!beginProcess(output)) return false;
        if (next == UINT64_MAX) return fail(output);
        return submitAndReceive(input, output);
    }
    bool beginProcess(float* const output[2]) noexcept
    {
        clearIdentity();
        if (identityEnabled) identity.called = true;
        if (!shared || failed)
        {
            if (identityEnabled) identity.state = !shared
                ? (detached ? CallIdentity::State::detached : CallIdentity::State::absent) : CallIdentity::State::faulted;
            clear(output); return false;
        }
        return true;
    }
    bool submitAndReceive(Packet& packet, float* const output[2]) noexcept
    {
        packet.sequence = next; packet.count = frames;
        if (acquire(shared->ready) != 1 || acquire(shared->stop)) return fail(output);
        // SetEvent can fail AFTER push has published. In this SPSC ring only
        // this render owner advances write, so retain that irreversible input
        // publication separately from the existing notification/fault result.
        const auto beforeWrite = identityEnabled ? acquire(shared->input.write) : 0;
        const bool submitted = pushWorkerInput(shared->input, packet, inputReady);
        if (identityEnabled && (submitted || acquire(shared->input.write) != beforeWrite))
        { identity.inputPublished = true; identity.inputSequence = packet.sequence; }
        if (!submitted) return fail(output);
        if (timingEnabled) { lastInputSequence = next; lastInputPushQpc = timingTick(); }
        if (next++ - first < delay)
        { if (identityEnabled) identity.state = CallIdentity::State::priming; clear(output); return true; }
        Packet result;
        const auto checkBegin = timingEnabled ? timingTick() : 0;
        const bool found = renderAt(shared->output, next - 1 - delay, result, dropped);
        const auto checkEnd = timingEnabled ? timingTick() : 0;
        if (!found || result.count != frames || result.flags)
        {
            ++misses;
            if (timingEnabled && !firstMiss.present)
            {
                firstMiss.present = true; firstMiss.inputSequence = next - 1; firstMiss.expectedSequence = next - 1 - delay;
                firstMiss.checkBeginQpc = checkBegin; firstMiss.checkEndQpc = checkEnd;
                firstMiss.inputPushQpc = lastInputPushQpc; firstMiss.foundOutput = found;
                firstMiss.resultCount = result.count; firstMiss.resultFlags = result.flags;
                // Independent observations: the worker can advance between loads.
                firstMiss.inputRead = acquire(shared->input.read); firstMiss.inputWrite = acquire(shared->input.write);
                firstMiss.outputRead = acquire(shared->output.read); firstMiss.outputWrite = acquire(shared->output.write);
                firstMiss.ready = acquire(shared->ready); firstMiss.stop = acquire(shared->stop); firstMiss.active = acquire(shared->active);
                firstMiss.hasOutputHead = firstMiss.outputRead != firstMiss.outputWrite;
                if (firstMiss.hasOutputHead)
                    firstMiss.outputHeadSequence = shared->output.packets[firstMiss.outputRead & (capacity - 1)].sequence;
            }
            return fail(output);
        }
        for (uint32_t i = 0; i < frames; ++i)
            for (int c = 0; c < 2; ++c)
                if (!std::isfinite(result.audio[c][i])) return fail(output);
        for (int c = 0; c < 2; ++c)
        { std::copy_n(result.audio[c].data(), frames, output[c]); last[c] = output[c][frames - 1]; }
        ++accepted;
        if (identityEnabled)
        { identity.state = CallIdentity::State::accepted; identity.outputAccepted = true; identity.outputSequence = result.sequence; }
        return true;
    }
public:
    bool faulted() const noexcept { return failed; }
    void detach() noexcept
    {
        shared = nullptr; inputReady = nullptr; detached = true; clearIdentity();
        if (identityEnabled) identity.state = CallIdentity::State::detached;
    } // No future channel/event access.
    uint64_t deadlineMisses() const noexcept { return misses; }
    uint64_t lateDropped() const noexcept { return dropped; }
    uint64_t acceptedOutputs() const noexcept { return accepted; }
    uint32_t latencyFrames() const noexcept { return delay * frames; }
    void enableTiming(bool enabled) noexcept { timingEnabled = enabled; }
    const DeadlineMissTiming& firstDeadlineMiss() const noexcept { return firstMiss; }
    uint64_t timingInputSequence() const noexcept { return lastInputSequence; }
    int64_t timingInputPushQpc() const noexcept { return lastInputPushQpc; }
    void enableIdentity(bool enabled) noexcept { identityEnabled = enabled; clearIdentity(); }
    void clearIdentity() noexcept
    { identity = {}; if (identityEnabled) identity.state = CallIdentity::State::absent; }
    const CallIdentity& callIdentity() const noexcept { return identity; }
    void abort(float* const output[2]) noexcept
    {
        clearIdentity();
        if (identityEnabled) identity.state = CallIdentity::State::faulted;
        if (!failed) fail(output); else clear(output);
    }
    bool acceptsBurst(uint32_t maximumFrames) const noexcept
    { return maximumFrames != 0 && (uint64_t(maximumFrames) + frames - 1) / frames <= delay; }
private:
    static int64_t timingTick() noexcept
    { LARGE_INTEGER tick{}; return QueryPerformanceCounter(&tick) ? tick.QuadPart : 0; }
    static void clear(float* const output[2]) noexcept
    { if (output) for (int c = 0; c < 2; ++c) if (output[c]) std::fill_n(output[c], frames, 0.0f); }
    bool fail(float* const output[2]) noexcept
    {
        if (identityEnabled)
        { identity.state = CallIdentity::State::faulted; identity.outputAccepted = false; identity.outputSequence = 0; }
        failed = true; clear(output);
        // A bounded 64-sample ramp from the last accepted value, then latched
        // silence. Late data can never restart audio at uncontrolled gain.
        if (output) for (int c = 0; c < 2; ++c) if (output[c])
            for (uint32_t i = 0; i < 64; ++i) output[c][i] = last[c] * (1.0f - float(i + 1) / 64.0f);
        return false;
    }
    Shared* shared = nullptr;
    HANDLE inputReady = nullptr; // Borrowed until detach or render-thread join.
    uint64_t first = 0, next = 0, dropped = 0, misses = 0, accepted = 0;
    uint32_t delay = 0;
    bool failed = false;
    bool timingEnabled = false, identityEnabled = false, detached = false;
    CallIdentity identity;
    DeadlineMissTiming firstMiss;
    uint64_t lastInputSequence = 0;
    int64_t lastInputPushQpc = 0;
    float last[2]{};
};
}
