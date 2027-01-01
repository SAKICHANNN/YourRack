#pragma once
#include "DeadlinePipeline.h"
#include <atomic>

namespace aura::transport
{
// One control-thread offer/cancel/ack producer and one render-thread consumer.
// prepare requires both stopped. Mapping owners must observe the matching
// detach receipt (or join render) before stopping/unmapping either worker.
class GraphHandoff
{
public:
    enum class Phase : uint32_t { idle, offered, warming, fadingOut, restoring, silent, fadingIn, completed, rejected, faulted };
    struct CallIdentity
    {
        DeadlinePipeline::CallIdentity pipeline;
        uint64_t inputRequest = 0, outputRequest = 0;
        Phase phaseBefore = Phase::idle, outputPhase = Phase::idle, phaseAfter = Phase::idle;
        bool called = false, transition = false;
    };
    struct Snapshot
    {
        Phase phase = Phase::idle;
        uint64_t request = 0, firstSequence = 0, commitSequence = 0, acceptedCandidate = 0;
        HistoryKind historyKind = HistoryKind::unprepared;
        uint64_t historySamples = 0, warmupCoverageSamples = 0, warmupRequiredQuanta = 0;
        uint32_t oldLatency = 0, newLatency = 0, silenceFrames = 0;
        DWORD error = ERROR_SUCCESS;
        bool committed = false, detached = false;
    };
    static constexpr uint32_t maximumLatency = 524288;
    bool prepare(Shared& channel, uint32_t reservedQuanta, uint32_t selectedRate,
                 HANDLE inputReady = nullptr) noexcept
    {
        if (acquire(channel.ready) != 1) return false;
        const auto contract = preparedContract(channel);
        if (!supportedSampleRate(selectedRate) || !validHeader(channel, selectedRate, contract)
            || !fresh(channel) || !activePipe.prepare(channel, reservedQuanta, 1, inputReady)) return false;
        rate = selectedRate; quanta = reservedQuanta; owner = channel.ownerPid;
        activeContract = contract; candidateContract = descriptorContract = {};
        active = &channel; candidate = descriptor = nullptr; descriptorInputReady = nullptr; globalSequence = 1;
        activeIdentity.store(active); activeLatency.store(contract.latencySamples);
        fadeFrames = ((selectedRate + 99) / 100 + frames - 1) / frames * frames;
        fadePosition = silenceLeft = 0; gain = restoreFrom = 1;
        accepted = misses = dropped = candidateMisses = candidateDropped = 0;
        last[0] = last[1] = 0; failed = stoppedOnDeadline = false;
        lastOutputRequest = lastOfferedRequest = 0;
        timingEnabled = false; firstMiss = {};
        identityEnabled = false; activeOriginRequest = 0; clearIdentity();
        cancellation.store(0); info = {}; info.oldLatency = info.newLatency = contract.latencySamples;
        publishInfo(Phase::idle); return true;
    }
    bool offer(Shared& channel, uint64_t request, HANDLE inputReady = nullptr) noexcept
    {
        if (phase.load(std::memory_order_acquire) != Phase::idle) { SetLastError(ERROR_BUSY); return false; }
        if (acquire(channel.ready) != 1) { SetLastError(ERROR_INVALID_DATA); return false; }
        const auto contract = preparedContract(channel);
        if (!request || request <= lastOfferedRequest || &channel == activeIdentity.load(std::memory_order_acquire)
            || !validHeader(channel, rate, contract) || channel.ownerPid != owner || !fresh(channel))
        { SetLastError(ERROR_INVALID_DATA); return false; }
        descriptor = &channel; descriptorContract = contract; descriptorInputReady = inputReady;
        offeredRequest.store(request); offeredOld.store(activeLatency.load()); offeredNew.store(contract.latencySamples);
        offeredKind.store(contract.historyKind); offeredHistory.store(contract.historySamples);
        offeredCoverage.store(contract.warmupCoverageSamples); offeredWarmup.store(warmupQuanta(contract)); cancellation.store(0);
        Phase expected = Phase::idle;
        // Release only after the descriptor is complete. A concurrent active
        // fault wins this CAS rather than being overwritten by a new offer.
        if (!phase.compare_exchange_strong(expected, Phase::offered, std::memory_order_acq_rel, std::memory_order_acquire))
        { SetLastError(ERROR_BUSY); return false; }
        lastOfferedRequest = request;
        return true;
    }
    void cancel(DWORD error) noexcept
    {
        const auto p = phase.load(std::memory_order_acquire);
        if (p == Phase::offered || p == Phase::warming || p == Phase::fadingOut)
            cancellation.store(error ? error : ERROR_CANCELLED, std::memory_order_release);
    }
    bool acknowledge() noexcept
    {
        auto expected = phase.load(std::memory_order_acquire);
        if (expected != Phase::completed && expected != Phase::rejected) return false;
        return phase.compare_exchange_strong(expected, Phase::idle, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    bool idle() const noexcept { return phase.load(std::memory_order_acquire) == Phase::idle; }
    Snapshot snapshot() const noexcept
    {
        Snapshot result;
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            const auto serial = publication.load(std::memory_order_acquire);
            const auto p = phase.load(std::memory_order_acquire);
            if (serial & 1) continue;
            if (p == Phase::offered)
            {
                result = {}; result.phase = p; result.request = offeredRequest.load();
                result.oldLatency = offeredOld.load(); result.newLatency = offeredNew.load();
                result.historyKind = offeredKind.load(); result.historySamples = offeredHistory.load();
                result.warmupCoverageSamples = offeredCoverage.load(); result.warmupRequiredQuanta = offeredWarmup.load();
                result.silenceFrames = silenceFor(result.oldLatency, result.newLatency);
            }
            else
            {
                result.phase = p; result.request = status.request.load(); result.firstSequence = status.first.load();
                result.commitSequence = status.commit.load(); result.acceptedCandidate = status.accepted.load();
                result.historyKind = status.historyKind.load(); result.historySamples = status.history.load();
                result.warmupCoverageSamples = status.coverage.load(); result.warmupRequiredQuanta = status.warmup.load();
                result.oldLatency = status.oldLatency.load(); result.newLatency = status.newLatency.load();
                result.silenceFrames = status.silence.load(); result.error = status.error.load();
                result.committed = status.committed.load(); result.detached = status.detached.load();
            }
            if (serial == publication.load(std::memory_order_acquire) && p == phase.load(std::memory_order_acquire)) return result;
        }
        // Never return a possibly torn ownership-release receipt. The control
        // thread can poll again; this method does not wait on the render owner.
        result = {}; result.phase = phase.load(std::memory_order_acquire); return result;
    }
    bool process(const float* const input[2], float* const output[2]) noexcept
    {
        clearIdentity();
        if (identityEnabled)
        { identity.called = true; identity.phaseBefore = phase.load(std::memory_order_acquire); }
        lastOutputRequest = 0;
        if (failed || !active)
        {
            if (identityEnabled) { identity.pipeline.state = failed ? DeadlinePipeline::CallIdentity::State::faulted
                : DeadlinePipeline::CallIdentity::State::absent; identity.phaseAfter = identity.phaseBefore; }
            clear(output); return false;
        }
        if (!input || !output || !input[0] || !input[1] || !output[0] || !output[1] || globalSequence == UINT64_MAX)
            return fault(output, ERROR_INVALID_DATA);
        Packet inputPacket;
        // Snapshot before sharing input with either worker, including when the
        // caller's buffers alias or the first ring publication changes them.
        for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < frames; ++i)
        {
            if (!std::isfinite(input[c][i])) return fault(output, ERROR_INVALID_DATA);
            inputPacket.audio[c][i] = input[c][i];
        }
        if (!activeHealthy()) return fault(output, ERROR_BROKEN_PIPE);
        const auto current = phase.load(std::memory_order_acquire);
        if (current == Phase::offered)
        {
            candidate = descriptor; candidateContract = descriptorContract;
            info = {}; info.request = offeredRequest.load(); info.firstSequence = globalSequence;
            info.oldLatency = offeredOld.load(); info.newLatency = offeredNew.load();
            info.historyKind = candidateContract.historyKind; info.historySamples = candidateContract.historySamples;
            info.warmupCoverageSamples = candidateContract.warmupCoverageSamples; info.warmupRequiredQuanta = offeredWarmup.load();
            info.silenceFrames = silenceFor(info.oldLatency, info.newLatency);
            fadePosition = 0; gain = 1;
            if (cancellation.load(std::memory_order_acquire)) reject(cancellation.load());
            else if (!candidate || !validHeader(*candidate, rate, candidateContract) || candidate->ownerPid != owner
                || !fresh(*candidate) || !candidatePipe.prepare(*candidate, quanta, globalSequence, descriptorInputReady)) reject(ERROR_INVALID_DATA);
            else { candidatePipe.enableTiming(timingEnabled); candidatePipe.enableIdentity(identityEnabled); publishInfo(Phase::warming); }
        }
        else if (current == Phase::idle) info.phase = Phase::idle;
        float* oldOut[2]{oldBlock[0].data(), oldBlock[1].data()};
        const auto priorAccepted = activePipe.acceptedOutputs();
        const auto priorMisses = activePipe.deadlineMisses(), priorDropped = activePipe.lateDropped();
        const bool oldGood = activePipe.processValidatedInput(inputPacket, oldOut);
        if (identityEnabled)
        {
            identity.pipeline = activePipe.callIdentity();
            if (identity.pipeline.inputPublished) identity.inputRequest = activeOriginRequest;
            if (identity.pipeline.outputAccepted) identity.outputRequest = activeOriginRequest;
        }
        misses += activePipe.deadlineMisses() - priorMisses; dropped += activePipe.lateDropped() - priorDropped;
        if (timingEnabled && (!firstMiss.present || firstMiss.candidate) && activePipe.firstDeadlineMiss().present)
        { firstMiss = activePipe.firstDeadlineMiss(); firstMiss.graphRequest = info.committed ? info.request : 0; }
        if (!oldGood)
        {
            stoppedOnDeadline = activePipe.deadlineMisses() > priorMisses;
            return fault(output, ERROR_IO_DEVICE);
        }
        accepted += activePipe.acceptedOutputs() - priorAccepted;
        bool crossfade = false;
        if (candidate)
        {
            const auto cause = cancellation.load(std::memory_order_acquire);
            if (cause) reject(cause);
            else
            {
                float* candidateOut[2]{newBlock[0].data(), newBlock[1].data()};
                const auto beforeMisses = candidatePipe.deadlineMisses(), beforeDropped = candidatePipe.lateDropped();
                const bool candidateGood = validHeader(*candidate, rate, candidateContract) && candidate->ownerPid == owner
                    && candidatePipe.processValidatedInput(inputPacket, candidateOut);
                candidateMisses += candidatePipe.deadlineMisses() - beforeMisses;
                candidateDropped += candidatePipe.lateDropped() - beforeDropped;
                if (timingEnabled && !firstMiss.present && candidatePipe.firstDeadlineMiss().present)
                { firstMiss = candidatePipe.firstDeadlineMiss(); firstMiss.candidate = true; firstMiss.graphRequest = info.request; }
                info.acceptedCandidate = candidatePipe.acceptedOutputs();
                if (!candidateGood) reject(ERROR_IO_DEVICE);
                // Only complete, finite, flags-zero outputs accepted at their
                // exact deadline count. Unknown history uses the same coverage
                // budget but remains an approximate cold start, not convergence.
                else if (info.phase == Phase::warming && info.acceptedCandidate >= info.warmupRequiredQuanta)
                {
                    if (info.oldLatency != info.newLatency)
                    { fadePosition = 0; publishInfo(Phase::fadingOut); }
                    else if (activePipe.acceptedOutputs() > priorAccepted)
                    {
                        // Both outputs correspond to the same reserved sequence.
                        // One quantum blends and commits as a unit, so a candidate
                        // can be rejected before any of its PCM reaches the device.
                        if (const auto cancelled = cancellation.load(std::memory_order_acquire)) reject(cancelled);
                        else if (!validHeader(*candidate, rate, candidateContract) || candidate->ownerPid != owner)
                            reject(ERROR_INVALID_DATA);
                        else crossfade = true;
                    }
                }
            }
        }
        if (identityEnabled) identity.outputPhase = info.phase;
        // A latency increase repeats source time at the start of the new graph.
        // Mute only that prefix and start the fade on the next source sample.
        const uint32_t silentPrefix = info.phase == Phase::silent ? std::min(silenceLeft, frames) : 0;
        if (crossfade)
        {
            for (uint32_t i = 0; i < frames; ++i)
            {
                const float weight = fadeWeight(i + 1, frames);
                for (int c = 0; c < 2; ++c)
                    output[c][i] = std::lerp(oldBlock[c][i], newBlock[c][i], weight);
            }
            if (identityEnabled) identity.outputRequest = 0; // Mixed PCM has no single worker origin.
        }
        else for (uint32_t i = 0; i < frames; ++i)
        {
            if (info.phase == Phase::fadingOut) gain = 1.0f - fadeWeight(++fadePosition, fadeFrames);
            else if (info.phase == Phase::restoring) gain = std::lerp(restoreFrom, 1.0f, fadeWeight(++fadePosition, fadeFrames));
            else if (info.phase == Phase::fadingIn || info.phase == Phase::silent)
            {
                if (i < silentPrefix) gain = 0;
                else if (fadePosition < fadeFrames) gain = fadeWeight(++fadePosition, fadeFrames);
                else gain = 1;
            }
            else gain = 1;
            for (int c = 0; c < 2; ++c) output[c][i] = oldBlock[c][i] * gain;
        }
        for (int c = 0; c < 2; ++c) last[c] = output[c][frames - 1];
        if (info.committed && activePipe.acceptedOutputs() > priorAccepted
            && (info.phase == Phase::fadingIn || info.phase == Phase::completed || info.phase == Phase::idle))
            lastOutputRequest = info.request;
        ++globalSequence;
        if (crossfade) commit(true);
        else if (info.phase == Phase::fadingOut && fadePosition == fadeFrames)
        {
            const auto cause = cancellation.load(std::memory_order_acquire);
            if (cause) reject(cause);
            else if (!candidate || !validHeader(*candidate, rate, candidateContract) || candidate->ownerPid != owner)
                reject(ERROR_INVALID_DATA);
            else commit(); // This callback was OLD fade-out, ending at zero.
        }
        else if (info.phase == Phase::restoring && fadePosition == fadeFrames) publishInfo(Phase::rejected);
        else if (info.phase == Phase::silent)
        {
            silenceLeft -= silentPrefix;
            // A mixed silence/fade quantum is still a transition, so it does
            // not qualify as a submission ticket for the new worker.
            if (!silenceLeft) publishInfo(Phase::fadingIn);
        }
        else if (info.phase == Phase::fadingIn && fadePosition == fadeFrames) publishInfo(Phase::completed);
        else if (candidate) publishInfo(info.phase);
        if (identityEnabled)
        {
            identity.phaseAfter = info.phase;
            identity.transition = transitionPhase(identity.phaseBefore) || transitionPhase(identity.outputPhase)
                || transitionPhase(identity.phaseAfter);
        }
        return true;
    }
    void abort(float* const output[2]) noexcept
    {
        clearIdentity();
        if (identityEnabled)
        { identity.pipeline.state = DeadlinePipeline::CallIdentity::State::faulted; identity.phaseBefore = phase.load(std::memory_order_acquire); identity.phaseAfter = Phase::faulted; }
        lastOutputRequest = 0; if (failed) clear(output); else fault(output, ERROR_OPERATION_ABORTED);
    }
    // Only the render thread owns the output cursor. A partial quantum
    // already in that cursor needs no more work from the graph worker.
    uint32_t readyPrefix(uint32_t requested, uint32_t cursorOffset) const noexcept
    {
        if (cursorOffset > frames || !idle() || !activeHealthy()) return requested;
        const auto buffered = frames - cursorOffset;
        if (requested <= buffered) return requested;
        return buffered + std::min(requested - buffered, activePipe.availableFrames());
    }
    uint64_t outputRequest() const noexcept { return lastOutputRequest; } // Render owner, before successful physical submission.
    bool activeHealthy() const noexcept
    { return !failed && active && validHeader(*active, rate, activeContract) && active->ownerPid == owner; }
    uint64_t acceptedOutputs() const noexcept { return accepted; }
    uint64_t deadlineMisses() const noexcept { return misses + candidateMisses; }
    uint64_t activeDeadlineMisses() const noexcept { return misses; }
    uint64_t candidateDeadlineMisses() const noexcept { return candidateMisses; }
    bool stoppedOnActiveDeadline() const noexcept { return stoppedOnDeadline; }
    uint64_t lateDropped() const noexcept { return dropped + candidateDropped; }
    uint64_t activeLateDropped() const noexcept { return dropped; }
    uint64_t candidateLateDropped() const noexcept { return candidateDropped; }
    void enableTiming(bool enabled) noexcept
    { timingEnabled = enabled; activePipe.enableTiming(enabled); candidatePipe.enableTiming(enabled); }
    const DeadlineMissTiming& firstDeadlineMiss() const noexcept { return firstMiss; }
    uint64_t timingInputSequence() const noexcept { return activePipe.timingInputSequence(); }
    int64_t timingInputPushQpc() const noexcept { return activePipe.timingInputPushQpc(); }
    // Render-owner only. Initial graph origin is request0; a committed origin
    // survives later offers/acknowledgements. The commit callback emits old
    // or mixed PCM. Only a later full candidate quantum carries its request
    // for submission. Transition observations cannot prove static lineage.
    void enableIdentity(bool enabled) noexcept
    { identityEnabled = enabled; activePipe.enableIdentity(enabled); candidatePipe.enableIdentity(enabled); clearIdentity(); }
    void clearIdentity() noexcept
    {
        identity = {}; activePipe.clearIdentity(); candidatePipe.clearIdentity();
        if (identityEnabled) identity.pipeline.state = DeadlinePipeline::CallIdentity::State::absent;
    }
    const CallIdentity& callIdentity() const noexcept { return identity; }
    bool acceptsBurst(uint32_t maximumFrames) const noexcept
    { return maximumFrames && (uint64_t(maximumFrames) + frames - 1) / frames <= quanta; }
private:
    static float fadeWeight(uint32_t position, uint32_t duration) noexcept
    {
        // The cubic weight has zero slope at each endpoint. Complementary
        // crossfade weights stay gain-neutral for identical aligned signals.
        const double t = double(position) / double(duration);
        return static_cast<float>(t * t * (3.0 - 2.0 * t));
    }
    static bool transitionPhase(Phase selected) noexcept
    { return selected == Phase::offered || selected == Phase::warming || selected == Phase::fadingOut
        || selected == Phase::restoring || selected == Phase::silent || selected == Phase::fadingIn; }
    struct Published
    {
        std::atomic<uint64_t> request{0}, first{0}, commit{0}, accepted{0}, history{0}, coverage{0}, warmup{0};
        std::atomic<HistoryKind> historyKind{HistoryKind::unprepared};
        std::atomic<uint32_t> oldLatency{0}, newLatency{0}, silence{0};
        std::atomic<DWORD> error{0}; std::atomic<bool> committed{false}, detached{false};
    } status;
    static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<Shared*>::is_always_lock_free
        && std::atomic<uint32_t>::is_always_lock_free && std::atomic<Phase>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
    static_assert(std::atomic<HistoryKind>::is_always_lock_free);
    static bool fresh(Shared& s) noexcept
    { return !acquire(s.input.read) && !acquire(s.input.write) && !acquire(s.output.read) && !acquire(s.output.write) && !acquire(s.active); }
    static bool validHeader(Shared& s, uint32_t selectedRate, const PreparedContract& contract) noexcept
    {
        return acquire(s.ready) == 1 && !acquire(s.stop) && s.signature == magic && s.protocol == version && s.bytes == sizeof(Shared)
            && s.ownerPid && contract.sampleRate == selectedRate && validPreparedContract(contract)
            && contract.latencySamples <= maximumLatency && preparedContract(s) == contract;
    }
    static uint32_t silenceFor(uint32_t oldLatency, uint32_t newLatency) noexcept
    { return newLatency > oldLatency ? newLatency - oldLatency : 0; }
    static void clear(float* const output[2]) noexcept
    { if (output) for (int c = 0; c < 2; ++c) if (output[c]) std::fill_n(output[c], frames, 0.0f); }
    void publishInfo(Phase selected) noexcept
    {
        info.phase = selected; publication.fetch_add(1, std::memory_order_acq_rel);
        status.request.store(info.request); status.first.store(info.firstSequence); status.commit.store(info.commitSequence);
        status.accepted.store(info.acceptedCandidate); status.oldLatency.store(info.oldLatency); status.newLatency.store(info.newLatency);
        status.historyKind.store(info.historyKind); status.history.store(info.historySamples);
        status.coverage.store(info.warmupCoverageSamples); status.warmup.store(info.warmupRequiredQuanta);
        status.silence.store(info.silenceFrames); status.error.store(info.error);
        status.committed.store(info.committed); status.detached.store(info.detached);
        phase.store(selected, std::memory_order_release); publication.fetch_add(1, std::memory_order_release);
    }
    void reject(DWORD cause) noexcept
    {
        candidatePipe.detach(); candidate = descriptor = nullptr; descriptorInputReady = nullptr;
        info.error = cause; info.detached = true; info.committed = false;
        if (gain < 1) { restoreFrom = gain; fadePosition = 0; publishInfo(Phase::restoring); }
        else publishInfo(Phase::rejected);
    }
    void commit(bool crossfaded = false) noexcept
    {
        activePipe.detach(); active = nullptr; // Final access to OLD mapping has already completed.
        activePipe = candidatePipe; candidatePipe.detach(); active = candidate; candidate = descriptor = nullptr;
        descriptorInputReady = nullptr;
        activeContract = candidateContract;
        activeOriginRequest = info.request;
        activeIdentity.store(active, std::memory_order_release); activeLatency.store(info.newLatency, std::memory_order_release);
        info.commitSequence = globalSequence; info.committed = true; info.detached = true;
        silenceLeft = info.silenceFrames; fadePosition = 0; gain = crossfaded ? 1.0f : 0.0f;
        publishInfo(crossfaded ? Phase::completed : silenceLeft ? Phase::silent : Phase::fadingIn);
    }
    bool fault(float* const output[2], DWORD cause) noexcept
    {
        if (identityEnabled)
        {
            identity.pipeline.state = DeadlinePipeline::CallIdentity::State::faulted;
            identity.pipeline.outputAccepted = false; identity.pipeline.outputSequence = 0; identity.outputRequest = 0;
            identity.phaseAfter = Phase::faulted; identity.transition = transitionPhase(identity.phaseBefore);
        }
        lastOutputRequest = 0;
        failed = true; clear(output);
        if (output) for (int c = 0; c < 2; ++c) if (output[c])
            for (uint32_t i = 0; i < 64; ++i) output[c][i] = last[c] * (1.0f - float(i + 1) / 64);
        info.error = cause; publishInfo(Phase::faulted); return false;
    }
    DeadlinePipeline activePipe, candidatePipe;
    Shared* active = nullptr; Shared* candidate = nullptr; Shared* descriptor = nullptr;
    HANDLE descriptorInputReady = nullptr; // Published with descriptor by the offered release/CAS.
    PreparedContract activeContract, candidateContract, descriptorContract;
    std::atomic<Shared*> activeIdentity{nullptr};
    std::atomic<Phase> phase{Phase::idle}; std::atomic<DWORD> cancellation{0};
    std::atomic<uint64_t> publication{0}, offeredRequest{0};
    std::atomic<uint64_t> offeredHistory{0}, offeredCoverage{0}, offeredWarmup{0};
    std::atomic<HistoryKind> offeredKind{HistoryKind::unprepared};
    std::atomic<uint32_t> offeredOld{0}, offeredNew{0}, activeLatency{0};
    Snapshot info;
    uint64_t globalSequence = 1, accepted = 0, misses = 0, dropped = 0;
    uint64_t candidateMisses = 0, candidateDropped = 0;
    uint64_t lastOutputRequest = 0, lastOfferedRequest = 0, activeOriginRequest = 0;
    uint32_t rate = 0, quanta = 0, owner = 0, fadeFrames = 0, fadePosition = 0, silenceLeft = 0;
    bool failed = false, stoppedOnDeadline = false, timingEnabled = false, identityEnabled = false;
    float gain = 1, restoreFrom = 1, last[2]{};
    CallIdentity identity;
    DeadlineMissTiming firstMiss;
    std::array<std::array<float, frames>, 2> oldBlock{}, newBlock{};
};
}
