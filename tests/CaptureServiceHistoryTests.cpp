#include "transport/CaptureServiceHistory.h"
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>

using namespace aura::transport;
int main()
{
    unsigned count = 0, failed = 0;
    const auto check = [&](bool passed, const char* name)
    { ++count; if (!passed) { ++failed; std::cerr << name << '\n'; } };
    auto history = std::make_unique<CaptureServiceHistory>();
    aura::ClockBridge::CapacityRejection decision;
    decision.present = true; decision.statusBefore = aura::ClockBridge::Status::running;
    decision.capacityFrames = 32768; decision.writeHead = 40000; decision.acquiredTail = 7500;
    decision.usedFrames = 32500; decision.freeFrames = 268; decision.incomingFrames = 480; decision.pushedFramesBefore = 39873;
    CapturePublicationService capture;
    history->prepare(false); history->appendCapture(capture); history->reject(decision, 20, 30);
    check(!history->beginRender(1) && history->capture.total == 0 && !history->rejection.present, "disabled path records nothing");
    history->prepare(true);
    for (unsigned i = 0; i != 515; ++i)
    {
        capture.devicePosition = uint64_t(i) * 480; capture.frames = 480; capture.fifoAccepted = true;
        capture.publishBeginQpc = 10 + i * 10; capture.publishEndQpc = 15 + i * 10;
        history->appendCapture(capture);
    }
    check(history->capture.total == 515 && history->capture.count() == 512
        && history->capture.oldest(0).devicePosition == 1440 && history->capture.oldest(511).devicePosition == 514 * 480,
        "capture wraps in chronological order and retains full denominator");
    history->releasedFrames = 960;
    auto* inFlight = history->beginRender(100);
    check(inFlight && !inFlight->waitCompleted && inFlight->releasedFramesAfter == 960, "in-flight wait begins before freeze with known prior release counter");
    history->reject(decision, 150, 160);
    inFlight->waitCompleted = true; inFlight->wakeQpc = 200; inFlight->waitResult = 1;
    inFlight->countKnown = true; inFlight->frames = 480;
    inFlight->getCalled = true; inFlight->getBeginQpc = 201; inFlight->getEndQpc = 202;
    inFlight->releaseCalled = true; inFlight->releaseBeginQpc = 240; inFlight->releaseEndQpc = 241;
    inFlight->releasedFramesAfter = 1440; inFlight->lastSource.called = true; inFlight->sourceCalls = 1;
    inFlight->lastSource.cursorBefore = 123; inFlight->lastSource.cursorAfter = 379;
    inFlight->lastSource.fractionBefore = .5; inFlight->lastSource.fractionAfter = .75;
    inFlight->lastSource.callSucceeded = inFlight->lastSource.sourceBacked = true;
    inFlight->lastSource.headAcquired = true; inFlight->lastSource.acquiredHead = 500;
    inFlight->lastSource.sourceCallBeginQpc = 210; inFlight->lastSource.sourceCallEndQpc = 220;
    check(history->render.count() == 1 && history->render.oldest(0).waitBeginQpc == 100
        && history->render.oldest(0).releaseEndQpc == 241 && history->rejectionEndQpc == 160,
        "wait and render spanning the first rejection finish in their original record");
    history->appendCapture(capture);
    check(!history->beginRender(300) && history->render.total == 1 && history->capture.total == 515, "freeze blocks later records from either writer");
    decision.freeFrames = 0; history->reject(decision, 500, 600);
    check(history->rejection.freeFrames == 268 && history->rejectionBeginQpc == 150 && history->rejectionEndQpc == 160,
        "first exact rejection cannot be replaced by later context");
    CaptureServiceHistory::Context context;
    context.ownerPid = 7; context.workerPid = 11; context.captureThreadId = 13; context.renderThreadId = 17;
    context.hostQpcFrequency = 10000000; context.rawInputRate = context.clockInputRate = context.outputRate = 48000;
    std::ostringstream full; writeCaptureServiceHistory(full, *history, context); const auto fullJson = full.str();
    check(fullJson.find("\"freeFrames\":\"268\"") != std::string::npos
        && fullJson.find("\"captureTruncated\":true") != std::string::npos
        && fullJson.find("\"sourceCalls\":1") != std::string::npos
        && fullJson.find("\"trackedReleasedFramesAfter\":\"1440\"") != std::string::npos, "serialized exact decision, truncation and real source/release counters");
    history->prepare(true); auto* partial = history->beginRender(10);
    std::ostringstream missing; writeCaptureServiceHistory(missing, *history, context); const auto missingJson = missing.str();
    check(partial && missingJson.find("\"waitCompleted\":false") != std::string::npos
        && missingJson.find("\"countKnown\":false") != std::string::npos
        && missingJson.find("\"getBuffer\":{\"called\":false}") != std::string::npos
        && missingJson.find("\"acquiredTail\"") == std::string::npos
        && missingJson.find("\"waitResult\"") == std::string::npos, "unavailable stages and absent rejection never become fake numeric success");
    partial->lastSource.called = true; partial->lastSource.fractionBefore = std::numeric_limits<double>::quiet_NaN();
    partial->lastSource.fractionAfter = std::numeric_limits<double>::infinity();
    std::ostringstream invalid; writeCaptureServiceHistory(invalid, *history, context);
    check(invalid.str().find("\"fractionBefore\":null") != std::string::npos
        && invalid.str().find("\"fractionAfter\":null") != std::string::npos, "unexpected nonfinite observation preserves JSON absence instead of zero");
    history->prepare(true);
    check(history->recording() && !history->rejection.present && history->capture.total == 0 && history->render.total == 0,
        "stopped prepare clears all prior windows and failure identity");
    for (unsigned i = 0; i != 515; ++i)
    {
        auto* r = history->beginRender(i); r->waitCompleted = true; r->wakeQpc = i + 1;
        r->clock = {true, std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max(), -1};
        r->getCalled = r->releaseCalled = r->countKnown = true; r->frames = 8192;
        r->lastSource.called = r->lastSource.headAcquired = true;
        r->lastSource.cursorBefore = r->lastSource.cursorAfter = r->lastSource.acquiredHead = std::numeric_limits<uint64_t>::max();
        r->lastSource.fractionBefore = r->lastSource.fractionAfter = .99999999999999989;
        capture.devicePosition = capture.deviceQpc100ns = capture.publishedClockFramesAfter = std::numeric_limits<uint64_t>::max();
        history->appendCapture(capture);
    }
    check(history->render.total == 515 && history->render.count() == 512 && history->render.oldest(0).waitBeginQpc == 3,
        "render wraps independently without losing total count");
    std::ostringstream bounded; writeCaptureServiceHistory(bounded, *history, context); const auto boundedJson = bounded.str();
    check(boundedJson.size() < 2 * 1024 * 1024 && boundedJson.find("18446744073709551615") != std::string::npos,
        "bounded export preserves full-width driver/cursor counters");
    const auto completedWait = [](int64_t begin, int64_t duration, uint32_t result = 1)
    {
        NativeRenderService r;
        r.waitBeginQpc = begin; r.wakeQpc = begin + duration; r.waitCompleted = true; r.waitResult = result;
        return r;
    };
    const auto appendCompleted = [&](const NativeRenderService& value, uint32_t period = 480,
                                     uint32_t rate = 48000, int64_t frequency = 10000000)
    {
        if (auto* r = history->beginRender(value.waitBeginQpc))
        { *r = value; history->finishRender(*r, period, rate, frequency); }
    };
    // The retained v1063 native data-event wait, with its completed original
    // clock, release and source observations; no hardware is opened here.
    auto slow = completedWait(2809527102826, 388685);
    slow.countKnown = slow.getCalled = slow.releaseCalled = true; slow.frames = 480;
    slow.getBeginQpc = 2809527491706; slow.getEndQpc = 2809527491776;
    slow.releaseBeginQpc = 2809527493089; slow.releaseEndQpc = 2809527493129;
    slow.releasedFramesAfter = 1263840;
    slow.clock = {true, 1263360, 48000, 2809527491664, 0};
    slow.sourceCalls = 2; slow.lastSource.called = slow.lastSource.headAcquired = true;
    slow.lastSource.sourceCallBeginQpc = 2809527492474; slow.lastSource.sourceCallEndQpc = 2809527492993;
    slow.lastSource.requestedFrames = 256; slow.lastSource.acquiredHead = 1264927;
    slow.lastSource.cursorBefore = 1258897; slow.lastSource.cursorAfter = 1259153;
    slow.lastSource.callSucceeded = slow.lastSource.sourceBacked = true;
    history->prepare(true);
    for (unsigned i = 0; i < 20; ++i) appendCompleted(completedWait(slow.waitBeginQpc - 1000000 + i * 20000, 10000));
    appendCompleted(slow);
    const auto& first = history->firstSlowRenderWait;
    check(first.present && first.periodFrames == 480 && first.outputRate == 48000 && first.hostQpcFrequency == 10000000
        && first.completedBeforeEvent == 20 && first.precedingCount == 16 && first.precedingTruncated
        && first.preceding[0].waitBeginQpc == slow.waitBeginQpc - 920000
        && first.preceding[15].waitBeginQpc == slow.waitBeginQpc - 620000
        && first.event.waitBeginQpc == 2809527102826 && first.event.wakeQpc == 2809527491511
        && first.followingCount == 0 && !first.followingComplete(), "v1063 slow wait selects exact period and preceding completed records excluding itself");
    check(first.event.releaseEndQpc == 2809527493129 && first.event.releasedFramesAfter == 1263840
        && first.event.clock.position == 1263360 && first.event.sourceCalls == 2
        && first.event.lastSource.cursorAfter == 1259153 && first.event.lastSource.sourceBacked,
        "selected event retains the full original completed clock release and source record");
    auto* frozenFinish = history->beginRender(slow.wakeQpc + 100000);
    *frozenFinish = completedWait(slow.wakeQpc + 100000, 1000);
    history->reject(decision, slow.wakeQpc + 100001, slow.wakeQpc + 100002);
    history->finishRender(*frozenFinish, 480, 48000, 10000000);
    check(first.followingCount == 1 && !first.followingComplete() && !history->beginRender(slow.wakeQpc + 200000),
        "record begun before capture freeze can finish following window without admitting later records");
    std::ostringstream incompleteSlow; writeCaptureServiceHistory(incompleteSlow, *history, context);
    check(incompleteSlow.str().find("\"firstSlowRenderWait\":{\"present\":true") != std::string::npos
        && incompleteSlow.str().find("\"followingCount\":1") != std::string::npos
        && incompleteSlow.str().find("\"followingComplete\":false") != std::string::npos
        && incompleteSlow.str().find("\"event\":{\"waitBeginQpc\":\"2809527102826\"") != std::string::npos,
        "additive slow window JSON preserves explicit incomplete following observations and existing row schema");
    history->prepare(true);
    check(!first.present && first.precedingCount == 0 && first.followingCount == 0
        && !first.followingComplete() && history->completedRenderTotal == 0,
        "prepare clears first event metadata all retained rows and completion history");
    appendCompleted(completedWait(1, 200000));
    check(!first.present, "exact two-period wait does not select an event");
    appendCompleted(completedWait(300000, 200001));
    check(first.present && first.event.wakeQpc == 500001, "one QPC tick beyond two periods selects an event");
    for (const auto result : {0u, 2u, 3u, 258u, std::numeric_limits<uint32_t>::max()})
    {
        history->prepare(true); appendCompleted(completedWait(1, 388685, result));
        check(!first.present, "stop timer timeout and error wakes never select a native data-event wait");
    }
    for (unsigned invalidCase = 0; invalidCase < 8; ++invalidCase)
    {
        history->prepare(true); auto invalidWait = slow;
        uint32_t period = 480, rate = 48000; int64_t frequency = 10000000;
        if (invalidCase == 0) invalidWait.waitCompleted = false;
        if (invalidCase == 1) invalidWait.waitBeginQpc = 0;
        if (invalidCase == 2) invalidWait.waitBeginQpc = -1;
        if (invalidCase == 3) invalidWait.wakeQpc = invalidWait.waitBeginQpc;
        if (invalidCase == 4) invalidWait.wakeQpc = invalidWait.waitBeginQpc - 1;
        if (invalidCase == 5) period = 0;
        if (invalidCase == 6) rate = 0;
        if (invalidCase == 7) frequency = 0;
        appendCompleted(invalidWait, period, rate, frequency);
        check(!first.present, "absent unordered QPC or zero selecting metadata cannot fabricate a slow wait");
    }
    history->prepare(true); appendCompleted(slow, 480, 48000, -1);
    check(!first.present, "negative QPC frequency cannot select an event");
    history->prepare(true);
    appendCompleted(completedWait(1, std::numeric_limits<int64_t>::max() - 1), 48000, 48000, std::numeric_limits<int64_t>::max());
    check(!first.present, "large full-width frequency cannot overflow the two-period comparison into a false event");
    history->prepare(false); history->finishRender(slow, 480, 48000, 10000000);
    check(!first.present && history->completedRenderTotal == 0, "disabled optional recorder stores no first event or completed context");
    history->prepare(true); appendCompleted(slow);
    for (unsigned i = 0; i < 600; ++i)
    {
        auto later = slow;
        later.waitBeginQpc = slow.wakeQpc + 100000 + i * 100000;
        later.wakeQpc = later.waitBeginQpc + (i == 100 ? 400000 : 1000);
        later.clock.position = std::numeric_limits<uint64_t>::max();
        later.lastSource.cursorAfter = std::numeric_limits<uint64_t>::max();
        appendCompleted(later, 256, 96000, 10000000);
        history->appendCapture(capture);
    }
    check(history->render.total == 601 && first.present && first.completedBeforeEvent == 0 && first.precedingCount == 0
        && first.event.waitBeginQpc == slow.waitBeginQpc && first.periodFrames == 480 && first.outputRate == 48000
        && first.hostQpcFrequency == 10000000 && first.followingCount == 32 && first.followingComplete()
        && first.following[31].waitBeginQpc == slow.wakeQpc + 3200000,
        "first exact event and first 32 following completions remain immutable after a later slow wait and ring wrap");
    std::ostringstream slowExport; writeCaptureServiceHistory(slowExport, *history, context); const auto slowJson = slowExport.str();
    check(slowJson.size() < 2 * 1024 * 1024 && slowJson.find("\"followingComplete\":true") != std::string::npos
        && slowJson.find("\"completedBeforeEvent\":\"0\"") != std::string::npos
        && slowJson.find("observation selector only, not a glitch or failure threshold") != std::string::npos,
        "full rings plus bounded immutable slow window fit the existing JSON cap without an audio-quality verdict");
    check(history->prepare(true, true) && history->capture.retainedCapacity() == 32768
        && history->render.retainedCapacity() == 32768 && history->jsonByteLimit() == 64 * 1024 * 1024,
        "explicit finite diagnostic preallocates both larger rings before recording");
    const auto* captureStorage = history->capture.storage();
    const auto* renderStorage = history->render.storage();
    for (unsigned i = 0; i != 10229; ++i)
    {
        capture.devicePosition = i; history->appendCapture(capture);
        auto* r = history->beginRender(i + 1);
        r->waitCompleted = true; r->wakeQpc = i + 2; r->waitResult = 1;
        history->finishRender(*r, 512, 48000, 10000000);
    }
    check(history->capture.total == 10229 && history->capture.count() == 10229
        && history->capture.oldest(0).devicePosition == 0 && history->capture.oldest(10228).devicePosition == 10228
        && history->render.total == 10229 && history->render.count() == 10229
        && history->render.oldest(0).waitBeginQpc == 1 && history->render.oldest(10228).waitBeginQpc == 10229
        && history->capture.storage() == captureStorage && history->render.storage() == renderStorage,
        "observed 109 second service count keeps first and last records without changing storage");
    auto* extendedInFlight = history->beginRender(20000);
    history->reject(decision, 20001, 20002);
    extendedInFlight->waitCompleted = true; extendedInFlight->releaseCalled = true;
    extendedInFlight->releaseEndQpc = 20003;
    check(!history->beginRender(20004) && history->render.count() == 10230
        && history->render.oldest(10229).releaseEndQpc == 20003,
        "extended recording preserves the same first rejection and in-flight completion contract");

    check(history->prepare(true, true), "stopped extended recorder can prepare a new bounded observation");
    NativeRenderService saturated;
    saturated.waitCompleted = saturated.countKnown = saturated.getCalled = saturated.releaseCalled = true;
    saturated.waitBeginQpc = saturated.wakeQpc = saturated.getBeginQpc = saturated.getEndQpc
        = saturated.releaseBeginQpc = saturated.releaseEndQpc = std::numeric_limits<int64_t>::min();
    saturated.waitResult = saturated.frames = saturated.sourceCalls = std::numeric_limits<uint32_t>::max();
    saturated.getResult = saturated.releaseResult = std::numeric_limits<int32_t>::min();
    saturated.releasedFramesAfter = std::numeric_limits<uint64_t>::max();
    saturated.clock = {true, std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max(),
        std::numeric_limits<uint64_t>::max(), std::numeric_limits<int32_t>::min()};
    auto& source = saturated.lastSource;
    source.called = source.headAcquired = source.callSucceeded = source.sourceBacked = source.syntheticRecovery = true;
    source.sourceCallBeginQpc = source.sourceCallEndQpc = std::numeric_limits<int64_t>::min();
    source.requestedFrames = std::numeric_limits<uint32_t>::max();
    source.acquiredHead = source.cursorBefore = source.cursorAfter = std::numeric_limits<uint64_t>::max();
    source.fractionBefore = source.fractionAfter = std::numeric_limits<double>::denorm_min();
    capture.deviceQpc100ns = capture.publishedClockFramesAfter = std::numeric_limits<uint64_t>::max();
    capture.getBeginQpc = capture.getEndQpc = capture.publishBeginQpc = capture.publishEndQpc = std::numeric_limits<int64_t>::min();
    capture.frames = capture.flags = capture.requestedConcealmentFrames = std::numeric_limits<uint32_t>::max();
    capture.result = std::numeric_limits<int32_t>::min(); capture.timestampValid = capture.fifoAccepted = true;
    for (unsigned i = 0; i != 32768; ++i)
    {
        capture.devicePosition = i; history->appendCapture(capture);
        *history->beginRender(i) = saturated;
    }
    check(history->capture.count() == 32768 && history->capture.total == 32768
        && history->capture.oldest(0).devicePosition == 0 && history->render.count() == 32768,
        "full diagnostic capacity retains its first row without early truncation");
    capture.devicePosition = 32768; history->appendCapture(capture); *history->beginRender(32768) = saturated;
    check(history->capture.total == 32769 && history->capture.count() == 32768
        && history->capture.oldest(0).devicePosition == 1 && history->capture.oldest(32767).devicePosition == 32768
        && history->render.total == 32769 && history->render.count() == 32768,
        "diagnostic overflow retains chronological tail and full denominator rather than claiming complete coverage");
    size_t extendedBytes = 0;
    {
        std::ostringstream extendedExport; writeCaptureServiceHistory(extendedExport, *history, context);
        const auto json = extendedExport.str(); extendedBytes = json.size();
        check(extendedBytes < history->jsonByteLimit() && json.find("\"captureCapacity\":32768") != std::string::npos
            && json.find("\"renderCapacity\":32768") != std::string::npos
            && json.find("\"captureTruncated\":true") != std::string::npos
            && json.find("\"renderTruncated\":true") != std::string::npos,
            "full wide-field diagnostic export reports real capacities and overflow within its explicit byte bound");
    }
    check(history->prepare(false, true) && !history->enabled && !history->capture.diagnosticRecords
        && !history->render.diagnosticRecords && history->capture.count() == 0 && history->render.count() == 0
        && history->capture.retainedCapacity() == 512 && history->jsonByteLimit() == 2 * 1024 * 1024,
        "disabled prepare releases optional heap storage and restores default export and ring bounds");
    check(sizeof(CaptureServiceHistory) < 512 * 1024,
        "larger diagnostic record storage does not enlarge the inline history to a multi-megabyte stack object");
    std::cout << "{\"count\":" << count << ",\"failed\":" << failed << ",\"extendedBytes\":" << extendedBytes
        << ",\"historyObjectBytes\":" << sizeof(CaptureServiceHistory) << ",\"boundedBytes\":" << boundedJson.size()
        << ",\"failureWindow\":" << fullJson << ",\"absentStages\":" << missingJson << ",\"boundedWindow\":" << boundedJson
        << ",\"firstSlowWindow\":" << slowJson << "}\n";
    return failed ? 1 : 0;
}
