#pragma once
#include "ClockBridge.h"
#include "DeadlineTiming.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <iomanip>
#include <memory>
#include <new>
#include <ostream>

namespace aura::transport
{
// Capture and render have separate single-writer rings. Control reads only
// after BOTH native threads have joined. A capture rejection requests a freeze;
// a render record begun earlier may finish later and retains its whole bracket.
template<class Record> struct ServiceHistoryRing
{
    static constexpr uint32_t capacity = 512;
    static constexpr uint32_t diagnosticCapacity = 32768;
    std::array<Record, capacity> records{};
    std::unique_ptr<Record[]> diagnosticRecords;
    uint64_t total = 0;
    // Called with stopped writers only. Never grow storage in begin().
    bool prepare(bool extended) noexcept
    {
        diagnosticRecords.reset(); records = {}; total = 0;
        if (extended) diagnosticRecords.reset(new (std::nothrow) Record[diagnosticCapacity]{});
        return !extended || bool(diagnosticRecords);
    }
    uint32_t retainedCapacity() const noexcept { return diagnosticRecords ? diagnosticCapacity : capacity; }
    Record* storage() noexcept { return diagnosticRecords ? diagnosticRecords.get() : records.data(); }
    const Record* storage() const noexcept { return diagnosticRecords ? diagnosticRecords.get() : records.data(); }
    Record& begin() noexcept { auto& r = storage()[total++ % retainedCapacity()]; r = {}; return r; }
    uint32_t count() const noexcept { return uint32_t(std::min<uint64_t>(total, retainedCapacity())); }
    const Record& oldest(uint32_t index) const noexcept
    { return storage()[(total - count() + index) % retainedCapacity()]; }
};

struct CapturePublicationService
{
    int64_t getBeginQpc = 0, getEndQpc = 0, publishBeginQpc = 0, publishEndQpc = 0;
    uint64_t devicePosition = 0, deviceQpc100ns = 0, publishedClockFramesAfter = 0;
    uint32_t frames = 0, flags = 0, requestedConcealmentFrames = 0;
    int32_t result = 0;
    bool timestampValid = false, fifoAccepted = false;
};
struct NativeRenderService
{
    static constexpr uint32_t noExclusiveRetryWait = UINT32_MAX - 1; // Distinct from WAIT_FAILED.
    int64_t waitBeginQpc = 0, wakeQpc = 0, getBeginQpc = 0, getEndQpc = 0;
    int64_t releaseBeginQpc = 0, releaseEndQpc = 0;
    uint32_t waitResult = 0, frames = 0, sourceCalls = 0;
    uint32_t exclusiveRetryWait = noExclusiveRetryWait;
    uint64_t releasedFramesAfter = 0;
    bool waitCompleted = false, countKnown = false, getCalled = false, releaseCalled = false;
    int32_t getResult = 0, releaseResult = 0;
    RenderClockTiming clock;
    ClockBridge::SourceObservation lastSource;
};
struct CaptureServiceHistory
{
    // Render-owned completed records only. This selects an observation, never
    // an audio failure or a scheduler/driver diagnosis.
    struct SlowRenderWait
    {
        static constexpr uint32_t precedingCapacity = 16, followingCapacity = 32;
        bool present = false, precedingTruncated = false;
        uint32_t periodFrames = 0, outputRate = 0, precedingCount = 0, followingCount = 0;
        int64_t hostQpcFrequency = 0;
        uint64_t completedBeforeEvent = 0;
        std::array<NativeRenderService, precedingCapacity> preceding{};
        NativeRenderService event;
        std::array<NativeRenderService, followingCapacity> following{};
        bool followingComplete() const noexcept { return present && followingCount == followingCapacity; }
    } firstSlowRenderWait;
    std::array<NativeRenderService, SlowRenderWait::precedingCapacity> recentCompletedRender{};
    uint64_t completedRenderTotal = 0; // Render writer, before the first selected wait.
    bool enabled = false;
    ServiceHistoryRing<CapturePublicationService> capture;
    ServiceHistoryRing<NativeRenderService> render;
    // The producer alone writes the rejection payload; consumers only acquire
    // the freeze flag, never that payload. Export reads all data after join.
    std::atomic<bool> freezeRequested{false};
    ClockBridge::CapacityRejection rejection;
    int64_t rejectionBeginQpc = 0, rejectionEndQpc = 0;
    uint64_t releasedFrames = 0; // Render writer only; successful ReleaseBuffer.
    static_assert(std::atomic<bool>::is_always_lock_free);
    bool prepare(bool active, bool extended = false) noexcept // Stopped threads only.
    {
        enabled = false;
        const bool captureReady = capture.prepare(active && extended);
        const bool renderReady = render.prepare(active && extended);
        rejection = {};
        firstSlowRenderWait = {}; recentCompletedRender = {}; completedRenderTotal = 0;
        rejectionBeginQpc = rejectionEndQpc = 0; releasedFrames = 0;
        freezeRequested.store(false, std::memory_order_relaxed);
        if (!captureReady || !renderReady)
        {
            capture.prepare(false); render.prepare(false);
            return false;
        }
        enabled = active;
        return true;
    }
    size_t jsonByteLimit() const noexcept
    { return (capture.diagnosticRecords || render.diagnosticRecords ? size_t(64) : size_t(2)) * 1024 * 1024; }
    bool recording() const noexcept
    { return enabled && !freezeRequested.load(std::memory_order_acquire); }
    void appendCapture(CapturePublicationService record) noexcept
    { if (recording()) capture.begin() = record; }
    NativeRenderService* beginRender(int64_t wait) noexcept
    {
        if (!recording()) return nullptr;
        auto& record = render.begin(); record.waitBeginQpc = wait;
        record.releasedFramesAfter = releasedFrames; return &record;
    }
    // Finish exactly once for each non-null beginRender result, on its owning
    // render thread, after all original calls have filled the record. An
    // in-flight record may finish after capture requested the existing freeze.
    void finishRender(const NativeRenderService& record, uint32_t periodFrames,
                      uint32_t outputRate, int64_t hostQpcFrequency) noexcept
    {
        if (!enabled || !record.waitCompleted) return;
        auto& window = firstSlowRenderWait;
        if (window.present)
        {
            if (window.followingCount < window.followingCapacity)
                window.following[window.followingCount++] = record;
            return;
        }
        if (record.waitResult == 1 && record.waitBeginQpc > 0 && record.wakeQpc > record.waitBeginQpc
            && periodFrames && outputRate && hostQpcFrequency > 0
            && ratioGreater(uint64_t(record.wakeQpc - record.waitBeginQpc), uint64_t(hostQpcFrequency),
                            uint64_t(periodFrames) * 2, outputRate))
        {
            window.present = true; window.periodFrames = periodFrames; window.outputRate = outputRate;
            window.hostQpcFrequency = hostQpcFrequency; window.completedBeforeEvent = completedRenderTotal;
            window.precedingCount = uint32_t(std::min<uint64_t>(completedRenderTotal, window.precedingCapacity));
            window.precedingTruncated = completedRenderTotal > window.precedingCapacity;
            for (uint32_t i = 0; i < window.precedingCount; ++i)
                window.preceding[i] = recentCompletedRender[(completedRenderTotal - window.precedingCount + i) % window.precedingCapacity];
            window.event = record;
            return;
        }
        recentCompletedRender[completedRenderTotal++ % window.precedingCapacity] = record;
    }
    // Exact positive rational comparison avoids cross-product overflow and
    // floating-point rounding at the strict two-period boundary.
    static bool ratioGreater(uint64_t a, uint64_t b, uint64_t c, uint64_t d) noexcept
    {
        bool inverted = false;
        for (;;)
        {
            const auto left = a / b, right = c / d;
            if (left != right) return inverted ? left < right : left > right;
            const auto remainderLeft = a % b, remainderRight = c % d;
            if (!remainderLeft || !remainderRight)
                return inverted ? !remainderLeft && remainderRight : remainderLeft && !remainderRight;
            a = b; b = remainderLeft; c = d; d = remainderRight; inverted = !inverted;
        }
    }
    void reject(const ClockBridge::CapacityRejection& decision, int64_t begin, int64_t end) noexcept
    {
        if (!enabled || !decision.present || freezeRequested.load(std::memory_order_relaxed)) return;
        rejection = decision; rejectionBeginQpc = begin; rejectionEndQpc = end;
        freezeRequested.store(true, std::memory_order_release);
    }
    struct Context
    {
        uint32_t ownerPid = 0, workerPid = 0, alternateWorkerPid = 0;
        uint32_t captureThreadId = 0, renderThreadId = 0;
        uint32_t rawInputRate = 0, clockInputRate = 0, outputRate = 0;
        int64_t hostQpcFrequency = 0;
        bool fixedSrcActive = false, wasapiRender = true;
    };
};

// Private after-join diagnostic JSON, not an IPC or audio format. Integer host
// clocks/counters use strings to preserve their complete range in JS consumers.
inline void writeCaptureServiceHistory(std::ostream& out, const CaptureServiceHistory& history,
                                      const CaptureServiceHistory::Context& context)
{
    const auto number = [&](auto value) { out << '"' << value << '"'; };
    const auto boolean = [&](bool value) { out << (value ? "true" : "false"); };
    const auto real = [&](double value) { if (std::isfinite(value)) out << std::setprecision(17) << value; else out << "null"; };
    out << "{\"ownerPid\":" << context.ownerPid << ",\"workerPid\":" << context.workerPid
        << ",\"alternateWorkerPid\":" << context.alternateWorkerPid << ",\"captureThreadId\":" << context.captureThreadId
        << ",\"renderThreadId\":" << context.renderThreadId << ",\"hostQpcFrequency\":";
    number(context.hostQpcFrequency);
    out << ",\"rawInputRate\":" << context.rawInputRate << ",\"clockInputRate\":" << context.clockInputRate
        << ",\"outputRate\":" << context.outputRate << ",\"fixedSrcActive\":"; boolean(context.fixedSrcActive);
    out << ",\"enabled\":"; boolean(history.enabled);
    out << ",\"wasapiRender\":"; boolean(context.wasapiRender);
    out << ",\"frozenOnCapacityRejection\":"; boolean(history.freezeRequested.load(std::memory_order_relaxed));
    out << ",\"capacityRejection\":{\"present\":"; boolean(history.rejection.present);
    if (history.rejection.present)
    {
        const auto& d = history.rejection;
        out << ",\"beginQpc\":"; number(history.rejectionBeginQpc); out << ",\"endQpc\":"; number(history.rejectionEndQpc);
        out << ",\"statusBefore\":" << static_cast<unsigned>(d.statusBefore)
            << ",\"capacityFrames\":"; number(d.capacityFrames);
        out << ",\"writeHead\":"; number(d.writeHead); out << ",\"acquiredTail\":"; number(d.acquiredTail);
        out << ",\"usedFrames\":"; number(d.usedFrames); out << ",\"freeFrames\":"; number(d.freeFrames);
        out << ",\"incomingFrames\":" << d.incomingFrames << ",\"pushedFramesBefore\":"; number(d.pushedFramesBefore);
    }
    out << "},\"captureTotal\":"; number(history.capture.total);
    out << ",\"captureCount\":" << history.capture.count() << ",\"captureCapacity\":" << history.capture.retainedCapacity()
        << ",\"captureTruncated\":";
    boolean(history.capture.total > history.capture.retainedCapacity());
    out << ",\"capture\":[";
    for (uint32_t i = 0; i < history.capture.count(); ++i)
    {
        if (i) out << ','; const auto& r = history.capture.oldest(i);
        out << "{\"getBeginQpc\":"; number(r.getBeginQpc); out << ",\"getEndQpc\":"; number(r.getEndQpc);
        out << ",\"publishBeginQpc\":"; number(r.publishBeginQpc); out << ",\"publishEndQpc\":"; number(r.publishEndQpc);
        out << ",\"devicePosition\":"; number(r.devicePosition); out << ",\"deviceQpc100ns\":"; number(r.deviceQpc100ns);
        out << ",\"timestampValid\":"; boolean(r.timestampValid);
        out << ",\"frames\":" << r.frames << ",\"flags\":" << r.flags << ",\"requestedConcealmentFrames\":" << r.requestedConcealmentFrames
            << ",\"result\":" << r.result << ",\"fifoAccepted\":"; boolean(r.fifoAccepted);
        out << ",\"publishedClockFramesAfter\":"; number(r.publishedClockFramesAfter); out << '}';
    }
    out << "],\"renderTotal\":"; number(history.render.total);
    out << ",\"renderCount\":" << history.render.count() << ",\"renderCapacity\":" << history.render.retainedCapacity()
        << ",\"renderTruncated\":";
    boolean(history.render.total > history.render.retainedCapacity());
    const auto renderRecord = [&](const NativeRenderService& r)
    {
        out << "{\"waitBeginQpc\":"; number(r.waitBeginQpc); out << ",\"waitCompleted\":"; boolean(r.waitCompleted);
        if (r.waitCompleted) { out << ",\"wakeQpc\":"; number(r.wakeQpc); out << ",\"waitResult\":" << r.waitResult; }
        out << ",\"countKnown\":"; boolean(r.countKnown);
        if (r.countKnown) out << ",\"frames\":" << r.frames;
        out << ",\"getBuffer\":{\"called\":";
        boolean(r.getCalled);
        if (r.getCalled) { out << ",\"beginQpc\":"; number(r.getBeginQpc); out << ",\"endQpc\":"; number(r.getEndQpc); out << ",\"result\":" << r.getResult; }
        if (r.exclusiveRetryWait != NativeRenderService::noExclusiveRetryWait)
            out << ",\"exclusiveBufferErrorRetryWait\":" << r.exclusiveRetryWait;
        out << "},\"releaseBuffer\":{\"called\":"; boolean(r.releaseCalled);
        if (r.releaseCalled) { out << ",\"beginQpc\":"; number(r.releaseBeginQpc); out << ",\"endQpc\":"; number(r.releaseEndQpc); out << ",\"result\":" << r.releaseResult; }
        out << "},\"trackedReleasedFramesAfter\":"; number(r.releasedFramesAfter);
        out << ",\"clock\":{\"queried\":"; boolean(r.clock.queried);
        if (r.clock.queried) { out << ",\"position\":"; number(r.clock.position); out << ",\"frequency\":"; number(r.clock.frequency); out << ",\"deviceQpc100ns\":"; number(r.clock.deviceQpc100ns); out << ",\"result\":" << r.clock.result; }
        out << "},\"sourceCalls\":" << r.sourceCalls << ",\"lastSource\":{\"called\":";
        boolean(r.lastSource.called);
        if (r.lastSource.called)
        {
            const auto& s = r.lastSource;
            out << ",\"beginQpc\":"; number(s.sourceCallBeginQpc); out << ",\"endQpc\":"; number(s.sourceCallEndQpc);
            out << ",\"requestedFrames\":" << s.requestedFrames << ",\"headAcquired\":"; boolean(s.headAcquired);
            out << ",\"statusBefore\":" << static_cast<unsigned>(s.statusBefore) << ",\"statusAfter\":" << static_cast<unsigned>(s.statusAfter);
            if (s.headAcquired) { out << ",\"acquiredHead\":"; number(s.acquiredHead); }
            out << ",\"cursorBefore\":"; number(s.cursorBefore); out << ",\"fractionBefore\":"; real(s.fractionBefore);
            out << ",\"cursorAfter\":"; number(s.cursorAfter); out << ",\"fractionAfter\":"; real(s.fractionAfter);
            out << ",\"callSucceeded\":"; boolean(s.callSucceeded); out << ",\"sourceBacked\":"; boolean(s.sourceBacked);
            out << ",\"syntheticRecovery\":"; boolean(s.syntheticRecovery);
        }
        out << "}}";
    };
    out << ",\"render\":[";
    for (uint32_t i = 0; i < history.render.count(); ++i)
    {
        if (i) out << ',';
        renderRecord(history.render.oldest(i));
    }
    const auto& slow = history.firstSlowRenderWait;
    out << "],\"firstSlowRenderWait\":{\"present\":"; boolean(slow.present);
    out << ",\"precedingCapacity\":" << slow.precedingCapacity << ",\"followingCapacity\":" << slow.followingCapacity
        << ",\"precedingCount\":" << slow.precedingCount << ",\"followingCount\":" << slow.followingCount
        << ",\"precedingTruncated\":"; boolean(slow.precedingTruncated);
    out << ",\"followingComplete\":"; boolean(slow.followingComplete());
    if (slow.present)
    {
        out << ",\"periodFrames\":" << slow.periodFrames << ",\"outputRate\":" << slow.outputRate << ",\"hostQpcFrequency\":";
        number(slow.hostQpcFrequency); out << ",\"completedBeforeEvent\":"; number(slow.completedBeforeEvent);
        out << ",\"preceding\":[";
        for (uint32_t i = 0; i < slow.precedingCount; ++i) { if (i) out << ','; renderRecord(slow.preceding[i]); }
        out << "],\"event\":"; renderRecord(slow.event);
        out << ",\"following\":[";
        for (uint32_t i = 0; i < slow.followingCount; ++i) { if (i) out << ','; renderRecord(slow.following[i]); }
        out << ']';
    }
    out << ",\"selector\":\"First completed native data-event wait with ordered positive QPC lasting more than two actual periods; observation selector only, not a glitch or failure threshold. Following rows are completed original render iterations and can be incomplete after stop, drain or capture freeze.\"}";
    out << ",\"claimLimit\":\"Control export after both joins only. Independent capture/render writers share host QPC frequency; require positive frequency and ordered positive ticks. Driver QPC uses100ns units. Capture rows reached FIFO publication, not every API call; fifoAccepted is independent of later continuity failure. Requested concealment is the continuity decision, not proof of published repair; inspect fifoAccepted and the actual counter. Published counter is clock-input units and includes repair frames; fixedSRC may lack an exact inner rejection. Head includes initial filter history. Render history covers native WASAPI waits, including stop/error wakes; ASIO has no render history here. Tracked release counter starts after initial prefill and excludes drain and callbacks begun after freeze; use matched-window deltas, not absolute cross-counter equality. A wait/render begun before freeze may finish after it; compare nonoverlapping common-host windows and inspect missing/failed stages. No isolated CPU/scheduler/driver cause, acoustic or latency guarantee.\"}";
}
}
