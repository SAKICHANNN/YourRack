#pragma once
#include "CaptureCallTiming.h"
#include <array>
#include <algorithm>
#include <cstdint>

namespace aura::transport
{
// Optional, single processing/render-thread writers. Owners inspect only after
// native thread exit/join. No shared IPC fields or runtime publication.
struct DeadlineMissTiming
{
    bool present = false, candidate = false, hasOutputHead = false, foundOutput = false;
    uint64_t inputSequence = 0, expectedSequence = 0, graphRequest = 0, outputHeadSequence = 0;
    int64_t checkBeginQpc = 0, checkEndQpc = 0, inputPushQpc = 0;
    uint32_t inputRead = 0, inputWrite = 0, outputRead = 0, outputWrite = 0;
    uint32_t ready = 0, stop = 0, active = 0, resultCount = 0, resultFlags = 0;
};
struct WorkerBlockTiming
{
    uint64_t sequence = 0;
    int64_t popQpc = 0, processStartQpc = 0, processEndQpc = 0, pushBeginQpc = 0, pushQpc = 0;
    // Optional Windows thread accounting, not QPC ticks or CPU-cycle conversion.
    // Raw samples can have coarser granularity than their 100ns representation.
    struct ExecutionSample
    {
        bool valid = false;
        uint32_t error = 0;
        uint64_t kernel100ns = 0, user100ns = 0;
    } executionStart, executionEnd;
};
struct WorkerTimingTail
{
    static constexpr uint32_t capacity = 32;
    std::array<WorkerBlockTiming, capacity> blocks{};
    uint64_t total = 0;
    WorkerBlockTiming& append(uint64_t sequence, int64_t popQpc) noexcept
    {
        auto& block = blocks[total++ % capacity]; block = {}; block.sequence = sequence; block.popQpc = popQpc;
        return block;
    }
    uint32_t count() const noexcept { return uint32_t(std::min<uint64_t>(total, capacity)); }
    const WorkerBlockTiming& oldest(uint32_t index) const noexcept
    { return blocks[(total - count() + index) % capacity]; }
};
struct RenderClockTiming
{
    // The existing GetPosition observation; never an extra audio-thread query.
    // Position units require frequency; device QPC is always in 100 ns units.
    bool queried = false;
    uint64_t position = 0, frequency = 0, deviceQpc100ns = 0;
    int32_t result = 0;
};
struct RenderCallbackTiming
{
    uint64_t callback = 0;
    uint32_t frames = 0;
    int64_t waitBeginQpc = 0, wakeQpc = 0, bufferQpc = 0, releaseQpc = 0;
    RenderClockTiming clock;
};
struct RenderQuantumTiming
{
    uint64_t callback = 0, inputSequence = 0;
    uint32_t frameOffset = 0;
    int64_t beginQpc = 0, inputPushQpc = 0, endQpc = 0;
    bool processedOutput = false, drain = false;
};
// First SRC shortage, distinct from a worker deadline miss. Render owns this
// metadata and its fixed window; inspect only after native thread join.
struct SourceStarvationObservation
{
    uint64_t underruns = 0, insertedFrames = 0, episodes = 0, pushedFrames = 0, renderedFrames = 0;
    uint64_t deadlineMisses = 0, lateDropped = 0;
    uint32_t clockStatus = 0, targetFrames = 0, capacityFrames = 0;
    int filterLookahead = 0;
    double availableInputFrames = 0, committedCorrectionPpm = 0;
    RenderQuantumTiming quantum;
};
struct SourceStarvationRenderWindow
{
    static constexpr uint32_t callbackCapacity = 8, quantumCapacity = 16;
    bool present = false, qpcUnavailable = false;
    uint32_t callbackCount = 0, precedingCallbacks = 0, quantumCount = 0, precedingQuanta = 0;
    bool precedingCallbacksTruncated = false, precedingQuantaTruncated = false;
    SourceStarvationObservation observation;
    std::array<RenderCallbackTiming, callbackCapacity> callbacks{};
    std::array<RenderQuantumTiming, quantumCapacity> quanta{};
    bool complete() const noexcept
    { return present && callbackCount == precedingCallbacks + callbackCapacity / 2
        && quantumCount == precedingQuanta + quantumCapacity / 2; }
    void appendCallback(RenderCallbackTiming record) noexcept
    { if (present && callbackCount < precedingCallbacks + callbackCapacity / 2) callbacks[callbackCount++] = record; }
    void appendQuantum(RenderQuantumTiming record) noexcept
    { if (present && quantumCount < precedingQuanta + quantumCapacity / 2) quanta[quantumCount++] = record; }
    void finishCallback(const RenderCallbackTiming& record) noexcept
    {
        if (!present || !callbackCount || record.callback > callbacks[callbackCount - 1].callback) return;
        for (uint32_t i = 0; i < callbackCount; ++i)
            if (callbacks[i].callback == record.callback)
            {
                callbacks[i].bufferQpc = record.bufferQpc;
                callbacks[i].releaseQpc = record.releaseQpc;
                break;
            }
    }
};
struct RenderTimingTail
{
    static constexpr uint32_t callbackCapacity = 16, quantumCapacity = 32;
    bool enabled = false, frozen = false;
    int64_t frequency = 0;
    uint64_t callbackTotal = 0, quantumTotal = 0;
    std::array<RenderCallbackTiming, callbackCapacity> callbacks{};
    std::array<RenderQuantumTiming, quantumCapacity> quanta{};
    DeadlineMissTiming firstMiss;
    SourceStarvationRenderWindow firstSourceStarvation;
    RenderCallbackTiming* appendCallback(int64_t waitBegin, int64_t wake, int64_t buffer, uint32_t frameCount,
        const RenderClockTiming& clock = {}) noexcept
    {
        if (!enabled || frozen) return nullptr;
        auto& record = callbacks[callbackTotal++ % callbackCapacity];
        record = {callbackTotal, frameCount, waitBegin, wake, buffer, 0, clock};
        firstSourceStarvation.appendCallback(record); return &record;
    }
    void appendQuantum(const RenderQuantumTiming& record) noexcept
    { if (enabled && !frozen) { quanta[quantumTotal++ % quantumCapacity] = record; firstSourceStarvation.appendQuantum(record); } }
    bool markSourceStarvation(const SourceStarvationObservation& observation) noexcept
    {
        auto& window = firstSourceStarvation;
        if (!enabled || frequency <= 0 || window.present || window.qpcUnavailable || !observation.underruns) return false;
        if (observation.quantum.endQpc <= 0) { window.qpcUnavailable = true; return false; }
        window.observation = observation;
        window.precedingCallbacks = std::min(callbackCount(), window.callbackCapacity / 2);
        window.precedingQuanta = std::min(quantumCount(), window.quantumCapacity / 2);
        window.precedingCallbacksTruncated = callbackTotal > window.precedingCallbacks;
        window.precedingQuantaTruncated = quantumTotal > window.precedingQuanta;
        for (uint32_t i = 0; i < window.precedingCallbacks; ++i)
            window.callbacks[window.callbackCount++] = oldestCallback(callbackCount() - window.precedingCallbacks + i);
        for (uint32_t i = 0; i < window.precedingQuanta; ++i)
            window.quanta[window.quantumCount++] = oldestQuantum(quantumCount() - window.precedingQuanta + i);
        window.present = true; return true;
    }
    uint32_t callbackCount() const noexcept { return uint32_t(std::min<uint64_t>(callbackTotal, callbackCapacity)); }
    uint32_t quantumCount() const noexcept { return uint32_t(std::min<uint64_t>(quantumTotal, quantumCapacity)); }
    const RenderCallbackTiming& oldestCallback(uint32_t index) const noexcept
    { return callbacks[(callbackTotal - callbackCount() + index) % callbackCapacity]; }
    const RenderQuantumTiming& oldestQuantum(uint32_t index) const noexcept
    { return quanta[(quantumTotal - quantumCount() + index) % quantumCapacity]; }
};
// Capture-thread writer only; inspect after join. Device QPC is in 100 ns
// units, while begin/end use the host QPC frequency. Never compare raw ticks.
struct CaptureTimingTail
{
    enum class Stage : uint32_t { wait, nextPacket, getBuffer, decode, releaseBuffer, publish, sourceFeed };
    struct Record
    {
        Stage stage{};
        int64_t begin = 0, end = 0;
        uint64_t deviceFrame = 0, deviceQpc100ns = 0;
        uint32_t frames = 0, flags = 0;
        int32_t result = 0;
        bool serviceTimerArmed = false; // Wait-stage only; independent of native result.
        CaptureWaitCalls waitCalls;
        SourceFeedCalls sourceCalls;
    };
    static constexpr uint32_t capacity = 64;
    struct RecoveryWindow
    {
        bool present = false, anchored = false, timestampValid = false;
        uint64_t expectedPosition = 0, devicePosition = 0;
        uint32_t missingFrames = 0, packetFrames = 0, packetFlags = 0;
        uint32_t count = 0, precedingCount = 0;
        std::array<Record, capacity> records{};
    } firstRecovery;
    struct SourceStarvationWindow
    {
        static constexpr uint32_t capacity = 32;
        bool present = false, precedingTruncated = false;
        int64_t requestedQpc = 0, observedQpc = 0;
        uint32_t count = 0, precedingCount = 0;
        std::array<Record, capacity> records{};
        bool complete() const noexcept { return present && count == precedingCount + capacity / 2; }
    } firstSourceStarvation;
    std::array<Record, capacity> records{};
    uint64_t total = 0;
    bool enabled = false, frozen = false;
    void append(Record record) noexcept
    {
        if (!enabled || frozen) return;
        records[total++ % capacity] = record;
        if (firstRecovery.present && firstRecovery.count < firstRecovery.precedingCount + capacity / 2)
            firstRecovery.records[firstRecovery.count++] = record;
        auto& source = firstSourceStarvation;
        if (source.present && source.count < source.precedingCount + source.capacity / 2)
            source.records[source.count++] = record;
    }
    // Capture checks a render-owned atomic request, then copies ONLY its own
    // tail. observedQpc is the producer's check time, not the shortage time.
    void markSourceStarvation(int64_t requestedQpc, int64_t observedQpc) noexcept
    {
        auto& window = firstSourceStarvation;
        if (!enabled || frozen || window.present || requestedQpc <= 0 || observedQpc < requestedQpc) return;
        window.requestedQpc = requestedQpc; window.observedQpc = observedQpc;
        window.precedingCount = std::min(count(), window.capacity / 2);
        window.precedingTruncated = total > window.precedingCount;
        for (uint32_t i = 0; i < window.precedingCount; ++i)
            window.records[window.count++] = oldest(count() - window.precedingCount + i);
        window.present = true;
    }
    // After successful packet publication: keep the final 32 records through
    // the first repaired packet plus the next 32. Later recoveries and the
    // ordinary fault tail cannot overwrite this window. Single capture writer.
    void markRecovery(uint64_t expected, uint64_t position, uint32_t missing,
                      uint32_t packet, uint32_t flags, bool anchored, bool timestampValid) noexcept
    {
        if (!enabled || frozen || firstRecovery.present) return;
        firstRecovery.present = true; firstRecovery.anchored = anchored; firstRecovery.timestampValid = timestampValid;
        firstRecovery.expectedPosition = expected; firstRecovery.devicePosition = position;
        firstRecovery.missingFrames = missing; firstRecovery.packetFrames = packet; firstRecovery.packetFlags = flags;
        const auto available = count();
        firstRecovery.precedingCount = std::min(available, capacity / 2);
        for (uint32_t i = available - firstRecovery.precedingCount; i < available; ++i)
            firstRecovery.records[firstRecovery.count++] = oldest(i);
    }
    uint32_t count() const noexcept { return uint32_t(std::min<uint64_t>(total, capacity)); }
    const Record& oldest(uint32_t index) const noexcept
    { return records[(total - count() + index) % capacity]; }
};
}
