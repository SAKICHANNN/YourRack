#include "transport/SharedSilenceFeeder.h"
#include "transport/CaptureServiceWait.h"
#include <array>
#include <cstdint>
#include <iostream>
#include <string>
#include <type_traits>
#include <vector>

namespace
{
// API-contract doubles only: these do not initialise endpoints or establish
// Windows loopback behaviour. Calls use the exact production helper.
struct Fake
{
    UINT32 padding = 0, acquired = 0, released = 0;
    DWORD flags = 0;
    HRESULT queryError = S_OK, acquireError = S_OK, releaseError = S_OK, startError = S_OK;
    unsigned queries = 0, gets = 0, releases = 0, starts = 0;
    bool outstanding = false, order = true;
    std::string calls;
    bool operator==(const Fake&) const = default;
    HRESULT GetCurrentPadding(UINT32* p) noexcept
    { ++queries; calls += 'Q'; *p = padding; return queryError; }
    HRESULT GetBuffer(UINT32 n, BYTE** data) noexcept
    {
        ++gets; calls += 'G'; acquired = n;
        order &= !outstanding && n != 0;
        if (SUCCEEDED(acquireError)) outstanding = true;
        // Sentinel must never be dereferenced: SILENT ignores buffer contents.
        *data = reinterpret_cast<BYTE*>(1);
        return acquireError;
    }
    HRESULT ReleaseBuffer(UINT32 n, DWORD f) noexcept
    {
        ++releases; calls += 'R'; released = n; flags = f;
        order &= outstanding && n == acquired && f == AUDCLNT_BUFFERFLAGS_SILENT;
        outstanding = false;
        return releaseError;
    }
    HRESULT Start() noexcept { ++starts; calls += 'S'; order &= !outstanding; return startError; }
};
struct WaitApi
{
    struct State
    {
        bool createFails = false, armFails = false;
        unsigned creates = 0, arms = 0, waits = 0, closes = 0;
        unsigned ticks = 0;
        DWORD count = 0, milliseconds = 0, armedMilliseconds = 0;
        DWORD result = WAIT_TIMEOUT, error = ERROR_INVALID_HANDLE;
        DWORD createError = ERROR_INVALID_HANDLE, armError = ERROR_INVALID_HANDLE, waitError = ERROR_INVALID_HANDLE;
        bool clobberOnTick = false, zeroTicks = false;
        int64_t nextTick = 1000;
        std::string calls, timeline;
        std::array<HANDLE, 4> handles{};
    };
    static State state;
    static HANDLE timer() noexcept { return reinterpret_cast<HANDLE>(4); }
    static HANDLE create() noexcept
    {
        ++state.creates; state.calls += 'C'; state.timeline += 'C';
        if (state.createFails) state.error = state.createError;
        return state.createFails ? nullptr : timer();
    }
    static bool arm(HANDLE handle, DWORD milliseconds) noexcept
    {
        ++state.arms; state.calls += 'A'; state.timeline += 'A'; state.armedMilliseconds = milliseconds;
        const bool result = handle == timer() && !state.armFails;
        if (!result) state.error = state.armError;
        return result;
    }
    static DWORD wait(DWORD count, const HANDLE* handles, DWORD milliseconds) noexcept
    {
        ++state.waits; state.calls += 'W'; state.timeline += 'W'; state.count = count; state.milliseconds = milliseconds;
        state.handles = {};
        for (DWORD i = 0; i < count; ++i) state.handles[i] = handles[i];
        if (state.result == WAIT_FAILED) state.error = state.waitError;
        return state.result;
    }
    static DWORD error() noexcept { state.calls += 'E'; state.timeline += 'E'; return state.error; }
    static int64_t tick() noexcept
    {
        ++state.ticks; state.timeline += 'T';
        if (state.clobberOnTick) state.error = ERROR_READ_FAULT;
        return state.zeroTicks ? 0 : state.nextTick++;
    }
    static void close(HANDLE handle) noexcept
    {
        state.calls += 'X'; state.timeline += 'X';
        if (handle == timer()) ++state.closes; state.error = ERROR_OPERATION_ABORTED;
    }
};
WaitApi::State WaitApi::state;
struct FeedClock
{
    static inline unsigned ticks = 0;
    static inline int64_t next = 1000;
    static inline bool zero = false;
    static int64_t tick() noexcept { ++ticks; return zero ? 0 : next++; }
    static void reset() noexcept { ticks = 0; next = 1000; zero = false; }
};
static_assert(std::is_trivially_copyable_v<aura::transport::CaptureWaitCalls>
    && std::is_trivially_copyable_v<aura::transport::SourceFeedCalls>
    && std::is_standard_layout_v<aura::transport::NativeCallTiming>);
}
int main()
{
    std::vector<std::pair<std::string, bool>> tests;
    auto check = [&](const char* name, bool ok) { tests.emplace_back(name, ok); };
    Fake f;
    auto submit = [&](UINT32 size) { return aura::submitSharedSilence(f, f, size); };
    auto start = [&](UINT32 size) { return aura::primeAndStartSharedSilence(f, f, size); };
    auto r = start(480);
    check("fresh source primes exactly before Start", r.error == S_OK && r.frames == 480 && f.calls == "QGRS" && f.order);
    check("source buffer bytes never inspected or written", f.flags == AUDCLNT_BUFFERFLAGS_SILENT);
    f = {}; f.padding = 173; r = submit(480);
    check("shared padding admits exact remaining frames", r.frames == 307 && f.acquired == 307 && f.released == 307 && f.order);
    f = {}; f.padding = 480; r = submit(480);
    check("full buffer does not acquire or release a zero packet", r.error == S_OK && r.frames == 0 && f.calls == "Q");
    f = {}; f.padding = 481; r = submit(480);
    check("impossible padding fails before acquiring", r.error == E_UNEXPECTED && !f.gets && !f.releases);
    f = {}; r = submit(0);
    check("zero capacity rejected before APIs", r.error == E_INVALIDARG && f.calls.empty());
    f = {}; r = submit(8193);
    check("oversized source rejected before APIs", r.error == E_INVALIDARG && f.calls.empty());
    f = {}; r = submit(8192);
    check("maximum bounded source accepted", r.error == S_OK && r.frames == 8192 && f.order);
    f = {}; f.queryError = AUDCLNT_E_DEVICE_INVALIDATED; r = start(480);
    check("device invalidation propagates without GetBuffer or Start", r.error == AUDCLNT_E_DEVICE_INVALIDATED && f.calls == "Q");
    f = {}; f.acquireError = AUDCLNT_E_BUFFER_TOO_LARGE; r = start(480);
    check("acquire failure never releases unowned packet", r.error == AUDCLNT_E_BUFFER_TOO_LARGE && f.calls == "QG" && !f.outstanding);
    f = {}; f.releaseError = AUDCLNT_E_SERVICE_NOT_RUNNING; r = start(480);
    check("release failure prevents Start and counts no submitted frames", r.error == AUDCLNT_E_SERVICE_NOT_RUNNING && r.frames == 0 && f.calls == "QGR");
    f = {}; f.startError = AUDCLNT_E_RESOURCES_INVALIDATED; r = start(480);
    check("Start failure distinct from successful priming", r.error == AUDCLNT_E_RESOURCES_INVALIDATED && r.frames == 480 && f.calls == "QGRS");
    f = {}; f.padding = 480; r = start(480);
    check("already full client cannot impersonate a newly primed source", r.error == E_UNEXPECTED && !f.starts);
    f = {}; f.padding = 1; r = start(480);
    check("partial initial padding prevents source Start", r.error == E_UNEXPECTED && r.frames == 479 && !f.starts);
    bool healthy = true;
    for (UINT32 n = 0; n < 10000; ++n)
    {
        f = {}; f.padding = n % 481; r = submit(480);
        healthy &= r.error == S_OK && r.frames == 480-f.padding && f.order && !f.outstanding
            && f.gets == f.releases && f.starts == 0;
    }
    check("10000 variable-padding events preserve ownership and exact count", healthy);
    // A failed service is reported once; the helper does not retry or invent PCM.
    f = {}; f.acquireError = AUDCLNT_E_DEVICE_INVALIDATED; r = submit(480);
    check("service device loss is neither silence success nor automatic restart", r.error == AUDCLNT_E_DEVICE_INVALIDATED && r.frames == 0 && f.gets == 1 && f.starts == 0);
    aura::CaptureProgressDeadline progress(100);
    check("startup progress deadline has a fixed 2000ms boundary", !progress.expired(2099) && progress.expired(2100));
    check("wait budget shrinks with real capture progress age", progress.remaining(100) == 2000 && progress.remaining(2099) == 1);
    check("expired progress never starts another full wait", progress.remaining(2100) == 0 && progress.remaining(3000) == 0);
    using Service = aura::CaptureProgressDeadline::Service;
    check("loopback and exclusive input keep their own service deadlines", progress.waitMilliseconds(100, Service::loopback) == 10
        && progress.waitMilliseconds(100, Service::eventOnly) == 2000);
    check("short loopback service wait never exceeds remaining progress deadline", progress.waitMilliseconds(2099, Service::loopback) == 1
        && progress.waitMilliseconds(2100, Service::loopback) == 0);
    check("a late shared capture event allows a packet check, never an exclusive read",
        progress.waitMilliseconds(100, Service::sharedInput) == 15
        && !progress.timedOut(115, Service::sharedInput, WAIT_TIMEOUT)
        && progress.timedOut(115, Service::eventOnly, WAIT_TIMEOUT)
        && !progress.timedOut(115, Service::eventOnly, WAIT_OBJECT_0 + 1));
    check("the final shared wait is capped and an event cannot renew absent packets",
        progress.waitMilliseconds(2099, Service::sharedInput) == 1
        && progress.timedOut(2100, Service::sharedInput, WAIT_TIMEOUT)
        && progress.timedOut(2100, Service::sharedInput, WAIT_OBJECT_0 + 1));
    for (uint64_t now = 100; now <= 2100; now += 10)
    {
        f = {}; (void)submit(480); progress.accepted(now, 0);
    }
    check("successful keepalive events and zero capture do not renew progress", progress.expired(2100));
    check("repeated polling cannot extend absent capture progress", progress.waitMilliseconds(2100, Service::loopback) == 0
        && progress.waitMilliseconds(2100, Service::sharedInput) == 0);
    progress.accepted(2100, 480);
    check("accepted nonzero capture packet renews progress", !progress.expired(4099) && progress.expired(4100));
    // GetTickCount64's unsigned elapsed arithmetic remains correct at wrap.
    aura::CaptureProgressDeadline wrapping(UINT64_MAX-1000);
    check("progress uses monotonic elapsed duration across tick wrap", !wrapping.expired(998) && wrapping.expired(999));

    using ServiceWait = aura::transport::BasicCaptureServiceWait<WaitApi>;
    const HANDLE events[]{reinterpret_cast<HANDLE>(1), reinterpret_cast<HANDLE>(2), reinterpret_cast<HANDLE>(3)};
    WaitApi::state = {};
    {
        ServiceWait wait(false);
        const auto result = wait.wait(2, events, 1733);
        check("non-loopback keeps original handles and timeout without timer creation", !WaitApi::state.creates
            && !WaitApi::state.arms && WaitApi::state.count == 2 && WaitApi::state.milliseconds == 1733
            && WaitApi::state.handles[0] == events[0] && WaitApi::state.handles[1] == events[1]
            && result.status == WAIT_TIMEOUT && !result.serviceTimer && !result.timerArmed && !result.error
            && wait.failure().stage == ServiceWait::Failure::Stage::none);
    }
    check("disabled capture wait closes no borrowed handle", !WaitApi::state.closes);
    WaitApi::state = {};
    {
        ServiceWait wait(true);
        WaitApi::state.result = WAIT_OBJECT_0 + 3;
        const auto first = wait.wait(3, events, 10);
        check("private timer is last after stop capture and keepalive with original timeout", WaitApi::state.creates == 1
            && WaitApi::state.arms == 1 && WaitApi::state.armedMilliseconds == 10 && WaitApi::state.count == 4
            && WaitApi::state.milliseconds == 10 && WaitApi::state.handles == std::array<HANDLE, 4>{events[0],events[1],events[2],WaitApi::timer()});
        check("timer wake preserves raw native index and is only a service opportunity", first.status == WAIT_OBJECT_0 + 3
            && first.serviceTimer && first.timerArmed && !first.error);
        wait.wait(3, events, 1);
        check("each wait rearms and respects shorter remaining progress deadline", WaitApi::state.arms == 2 && WaitApi::state.armedMilliseconds == 1 && WaitApi::state.milliseconds == 1);
        bool originalIndices = true;
        for (DWORD index = 0; index < 3; ++index)
        {
            WaitApi::state.result = WAIT_OBJECT_0 + index;
            const auto result = wait.wait(3, events, 10);
            originalIndices &= result.status == WAIT_OBJECT_0 + index && !result.serviceTimer && !result.error;
        }
        check("original stop and audio event indices are never remapped", originalIndices);
        WaitApi::state.result = WAIT_TIMEOUT;
        const auto timeout = wait.wait(3, events, 10);
        check("armed native timeout is distinct from unavailable timer", timeout.status == WAIT_TIMEOUT && !timeout.serviceTimer
            && timeout.timerArmed && !WaitApi::state.closes && wait.failure().stage == ServiceWait::Failure::Stage::none);
        const auto beforeZero = WaitApi::state.arms;
        const auto zero = wait.wait(3, events, 0);
        check("expired deadline polls original events immediately without timer rearm", WaitApi::state.arms == beforeZero
            && WaitApi::state.count == 3 && !WaitApi::state.milliseconds && zero.status == WAIT_TIMEOUT && !zero.serviceTimer && !zero.timerArmed);
        WaitApi::state.result = WAIT_FAILED;
        const auto failed = wait.wait(3, events, 10);
        check("native wait failure propagates its own error with no hidden retry", failed.status == WAIT_FAILED
            && failed.error == ERROR_INVALID_HANDLE && !failed.serviceTimer && WaitApi::state.waits == 8);
    }
    check("capture wait releases its one private timer once", WaitApi::state.closes == 1);
    WaitApi::state = {}; WaitApi::state.createFails = true;
    {
        ServiceWait wait(true);
        const auto first = wait.wait(3, events, 10); wait.wait(3, events, 10);
        check("unavailable timer retains original wait and is not repeatedly created", WaitApi::state.creates == 1
            && !WaitApi::state.arms && !WaitApi::state.closes && WaitApi::state.count == 3 && WaitApi::state.waits == 2
            && !first.timerArmed && first.status == WAIT_TIMEOUT && wait.failure().stage == ServiceWait::Failure::Stage::create
            && wait.failure().error == ERROR_INVALID_HANDLE);
    }
    WaitApi::state = {}; WaitApi::state.armFails = true;
    {
        ServiceWait wait(true);
        const auto first = wait.wait(3, events, 10); wait.wait(3, events, 10);
        check("arm failure closes only optional timer and permanently returns to original path", WaitApi::state.arms == 1
            && WaitApi::state.closes == 1 && WaitApi::state.waits == 2 && WaitApi::state.count == 3 && WaitApi::state.milliseconds == 10
            && !first.timerArmed && first.status == WAIT_TIMEOUT && wait.failure().stage == ServiceWait::Failure::Stage::arm
            && wait.failure().error == ERROR_INVALID_HANDLE && WaitApi::state.error == ERROR_OPERATION_ABORTED);
    }
    check("failed timer is not closed twice at capture exit", WaitApi::state.closes == 1);
    WaitApi::state = {};
    {
        ServiceWait wait(true);
        const auto invalid = wait.wait(4, events, 10);
        check("invalid wait set fails before touching event handles", invalid.status == WAIT_FAILED
            && invalid.error == ERROR_INVALID_PARAMETER && !WaitApi::state.arms && !WaitApi::state.waits);
    }
    // Compare the SAME API contract with observation disabled/enabled. The
    // injected clocks establish exact fake brackets, not timing performance.
    const auto absent = [](const aura::transport::NativeCallTiming& call)
    { return !call.called && call.begin == 0 && call.end == 0 && call.result == 0; };
    const auto feedCase = [&](const char* name, Fake initial, UINT32 capacity)
    {
        Fake off = initial, on = initial;
        FeedClock::reset();
        const auto offResult = aura::submitSharedSilence<Fake,Fake,FeedClock>(off,off,capacity);
        const bool offSilent = FeedClock::ticks == 0;
        aura::transport::SourceFeedCalls calls;
        calls.padding = calls.getBuffer = calls.releaseBuffer = {19,23,29,true};
        calls.capacity = calls.paddingFrames = calls.requestedFrames = calls.submittedFrames = 31;
        calls.paddingKnown = true;
        const auto onResult = aura::submitSharedSilence<Fake,Fake,FeedClock>(on,on,capacity,&calls);
        const bool same = off == on && offResult.error == onResult.error && offResult.frames == onResult.frames;
        check((std::string(name)+" observation preserves every source API and result").c_str(),same && offSilent);
        const bool known = on.queries && SUCCEEDED(initial.queryError) && initial.padding <= capacity;
        const auto request = known ? capacity-initial.padding : 0;
        bool stages = calls.capacity == capacity && calls.paddingKnown == known && calls.requestedFrames == request
            && calls.submittedFrames == onResult.frames
            && calls.paddingFrames == (on.queries && SUCCEEDED(initial.queryError) ? initial.padding : 0);
        int64_t expectedTick = 1000;
        const auto call = [&](const aura::transport::NativeCallTiming& timing, bool called, HRESULT result)
        {
            if (!called) return absent(timing);
            const bool valid = timing.called && timing.begin == expectedTick && timing.end == expectedTick+1
                && timing.result == static_cast<int64_t>(result);
            expectedTick += 2;
            return valid;
        };
        stages &= call(calls.padding,on.queries != 0,initial.queryError);
        stages &= call(calls.getBuffer,on.gets != 0,initial.acquireError);
        stages &= call(calls.releaseBuffer,on.releases != 0,initial.releaseError);
        stages &= FeedClock::ticks == 2*(on.queries+on.gets+on.releases);
        check((std::string(name)+" timing has exact executed stages and clears absent fields").c_str(),stages);
    };
    feedCase("empty padding",Fake{},480);
    Fake sourceCase; sourceCase.padding = 173; feedCase("partial padding",sourceCase,480);
    sourceCase = {}; sourceCase.padding = 480; feedCase("full padding",sourceCase,480);
    sourceCase = {}; sourceCase.padding = 481; feedCase("out-of-range successful padding",sourceCase,480);
    feedCase("zero capacity",Fake{},0); feedCase("oversize capacity",Fake{},8193); feedCase("maximum capacity",Fake{},8192);
    sourceCase = {}; sourceCase.padding = 123; sourceCase.queryError = AUDCLNT_E_DEVICE_INVALIDATED;
    feedCase("padding HRESULT failure",sourceCase,480);
    sourceCase = {}; sourceCase.acquireError = AUDCLNT_E_BUFFER_TOO_LARGE; feedCase("GetBuffer HRESULT failure",sourceCase,480);
    sourceCase = {}; sourceCase.releaseError = AUDCLNT_E_SERVICE_NOT_RUNNING; feedCase("ReleaseBuffer HRESULT failure",sourceCase,480);
    sourceCase = {}; sourceCase.queryError = sourceCase.acquireError = sourceCase.releaseError = S_FALSE;
    feedCase("successful nonzero HRESULT",sourceCase,480);
    {
        FeedClock::reset(); FeedClock::zero = true;
        Fake source; aura::transport::SourceFeedCalls calls;
        const auto result = aura::submitSharedSilence<Fake,Fake,FeedClock>(source,source,480,&calls);
        check("zero QPC retains executed source calls rather than fabricating absence",result.error == S_OK && result.frames == 480
            && calls.padding.called && calls.getBuffer.called && calls.releaseBuffer.called && FeedClock::ticks == 6
            && calls.padding.begin == 0 && calls.padding.end == 0 && calls.releaseBuffer.begin == 0 && calls.releaseBuffer.end == 0);
    }
    struct WaitTrial
    {
        WaitApi::State state;
        ServiceWait::Result result;
        ServiceWait::Failure failure;
        aura::transport::CaptureWaitCalls calls;
    };
    const auto waitCase = [&](const char* name, WaitApi::State initial, bool loopback, DWORD count, DWORD milliseconds, const HANDLE* handles)
    {
        const auto trial = [&](bool observed)
        {
            WaitTrial result;
            result.calls.arm = result.calls.nativeWait = {13,17,19,true};
            result.calls.timeoutMs = result.calls.armError = 23;
            WaitApi::state = initial;
            {
                ServiceWait helper(loopback);
                result.result = helper.wait(count,handles,milliseconds,observed ? &result.calls : nullptr);
                result.failure = helper.failure();
            }
            result.state = WaitApi::state;
            return result;
        };
        const auto off = trial(false), on = trial(true);
        const bool same = off.result.status == on.result.status && off.result.error == on.result.error
            && off.result.serviceTimer == on.result.serviceTimer && off.result.timerArmed == on.result.timerArmed
            && off.failure.stage == on.failure.stage && off.failure.error == on.failure.error
            && off.state.creates == on.state.creates && off.state.arms == on.state.arms
            && off.state.waits == on.state.waits && off.state.closes == on.state.closes
            && off.state.count == on.state.count && off.state.milliseconds == on.state.milliseconds
            && off.state.armedMilliseconds == on.state.armedMilliseconds && off.state.handles == on.state.handles
            && off.state.calls == on.state.calls;
        check((std::string(name)+" observation preserves wait API order parameters ownership and errors").c_str(),same && off.state.ticks == 0);
        const bool valid = handles && count > 0 && count <= 3;
        const bool armCalled = valid && loopback && !initial.createFails && milliseconds != 0;
        int64_t expectedTick = 1000;
        bool metadata = on.calls.timeoutMs == milliseconds && on.calls.armError == (armCalled && initial.armFails ? initial.armError : 0);
        if (armCalled)
        {
            metadata &= on.calls.arm.called && on.calls.arm.begin == expectedTick && on.calls.arm.end == expectedTick+1
                && on.calls.arm.result == (initial.armFails ? 0 : 1);
            expectedTick += 2;
        }
        else metadata &= absent(on.calls.arm);
        if (valid) metadata &= on.calls.nativeWait.called && on.calls.nativeWait.begin == expectedTick
            && on.calls.nativeWait.end == expectedTick+1 && on.calls.nativeWait.result == static_cast<int64_t>(initial.result);
        else metadata &= absent(on.calls.nativeWait);
        metadata &= on.state.ticks == 2*(unsigned(armCalled)+unsigned(valid));
        check((std::string(name)+" wait metadata has raw results exact fake brackets and absent stages").c_str(),metadata);
    };
    WaitApi::State waitInitial;
    waitCase("non-loopback",waitInitial,false,2,1733,events);
    waitCase("armed timeout",waitInitial,true,3,10,events);
    waitInitial.result = WAIT_OBJECT_0+3; waitCase("private timer event",waitInitial,true,3,10,events);
    for (DWORD index = 0; index < 3; ++index)
    { waitInitial.result = index; waitCase((std::string("original event")+std::to_string(index)).c_str(),waitInitial,true,3,10,events); }
    waitInitial = {}; waitCase("zero budget",waitInitial,true,3,0,events);
    waitInitial = {}; waitInitial.createFails = true; waitInitial.createError = ERROR_NOT_ENOUGH_MEMORY; waitInitial.clobberOnTick = true;
    waitCase("failed timer creation",waitInitial,true,3,10,events);
    waitInitial = {}; waitInitial.armFails = true; waitInitial.armError = ERROR_BAD_COMMAND; waitInitial.clobberOnTick = true;
    waitCase("failed timer arm with clobbering clock",waitInitial,true,3,10,events);
    waitInitial = {}; waitInitial.result = WAIT_FAILED; waitInitial.waitError = ERROR_ACCESS_DENIED; waitInitial.clobberOnTick = true;
    waitCase("failed native wait with clobbering clock",waitInitial,true,3,10,events);
    waitInitial.armFails = true; waitInitial.armError = ERROR_BAD_COMMAND;
    waitCase("both arm and native wait fail",waitInitial,true,3,10,events);
    waitInitial = {}; waitCase("zero handle count",waitInitial,true,0,10,events);
    waitCase("oversize handle count",waitInitial,true,4,10,events);
    waitCase("null handle array",waitInitial,true,3,10,nullptr);
    {
        WaitApi::state = {}; WaitApi::state.armFails = true; WaitApi::state.result = WAIT_FAILED;
        WaitApi::state.armError = ERROR_BAD_COMMAND; WaitApi::state.waitError = ERROR_ACCESS_DENIED; WaitApi::state.clobberOnTick = true;
        ServiceWait helper(true); aura::transport::CaptureWaitCalls calls;
        const auto failed = helper.wait(3,events,10,&calls);
        check("failed calls save Win32 errors before end tick and cleanup",failed.error == ERROR_ACCESS_DENIED
            && helper.failure().error == ERROR_BAD_COMMAND && calls.armError == ERROR_BAD_COMMAND
            && calls.arm.result == 0 && calls.nativeWait.result == INT64_C(4294967295)
            && WaitApi::state.timeline.find("AETX") != std::string::npos && WaitApi::state.timeline.find("WET") != std::string::npos);
        const auto second = helper.wait(3,events,10,&calls);
        check("observed arm failure remains disabled and clears stale arm timing on next wait",!second.timerArmed
            && WaitApi::state.arms == 1 && WaitApi::state.closes == 1 && absent(calls.arm) && calls.armError == 0
            && calls.nativeWait.called && helper.failure().error == ERROR_BAD_COMMAND);
    }
    {
        WaitApi::state = {}; WaitApi::state.zeroTicks = true;
        ServiceWait helper(true); aura::transport::CaptureWaitCalls calls;
        const auto result = helper.wait(3,events,10,&calls);
        check("zero QPC retains executed arm and wait stages",result.status == WAIT_TIMEOUT && calls.arm.called && calls.nativeWait.called
            && calls.arm.begin == 0 && calls.arm.end == 0 && calls.nativeWait.begin == 0 && calls.nativeWait.end == 0 && WaitApi::state.ticks == 4);
    }
    // Actual production helper, private events/timer only. No endpoint or audio
    // engine is opened. Timing is recorded, never used as a pass threshold.
    struct NativeSample { DWORD status; bool timer; LONGLONG ticks; bool armed; };
    std::vector<NativeSample> nativeSamples;
    nativeSamples.reserve(16);
    LARGE_INTEGER frequency{};
    HANDLE nativeEvents[]{CreateEventW(nullptr, TRUE, TRUE, nullptr), CreateEventW(nullptr, TRUE, TRUE, nullptr), CreateEventW(nullptr, TRUE, TRUE, nullptr)};
    const bool nativeReady = nativeEvents[0] && nativeEvents[1] && nativeEvents[2] && QueryPerformanceFrequency(&frequency);
    check("native no-audio wait fixture owns three private events and QPC", nativeReady);
    if (nativeReady)
    {
        aura::transport::CaptureServiceWait wait(true);
        bool precedence = true;
        for (DWORD index = 0; index < 3; ++index)
        {
            const auto result = wait.wait(3, nativeEvents, 10);
            precedence &= result.status == WAIT_OBJECT_0 + index && !result.error && !result.serviceTimer;
            precedence &= ResetEvent(nativeEvents[index]) != FALSE;
        }
        check("native simultaneous signals preserve stop then capture then keepalive precedence", precedence);
        bool nativeHealthy = true;
        for (int i = 0; i < 16; ++i)
        {
            LARGE_INTEGER begin{}, end{};
            nativeHealthy &= QueryPerformanceCounter(&begin) != FALSE;
            const auto result = wait.wait(3, nativeEvents, 10);
            nativeHealthy &= QueryPerformanceCounter(&end) != FALSE;
            nativeSamples.push_back({result.status, result.serviceTimer, end.QuadPart - begin.QuadPart, result.timerArmed});
            nativeHealthy &= !result.error && ((result.status == WAIT_OBJECT_0 + 3 && result.serviceTimer && result.timerArmed)
                || (result.status == WAIT_TIMEOUT && !result.serviceTimer));
        }
        check("native one-shot waits retain timer or timeout semantics with no timing qualification", nativeHealthy);
    }
    bool nativeClosed = true;
    for (auto handle : nativeEvents) if (handle) nativeClosed &= CloseHandle(handle) != FALSE;
    check("native fixture releases every own event after waits end", nativeClosed);
    unsigned failures = 0;
    std::cout << "{\"offlineOnly\":true,\"hardwareOpened\":false,\"cases\":[";
    for (size_t i = 0; i < tests.size(); ++i)
    {
        if (i) std::cout << ',';
        std::cout << "{\"name\":\"" << tests[i].first << "\",\"passed\":" << (tests[i].second ? "true" : "false") << '}';
        failures += !tests[i].second;
    }
    std::cout << "],\"count\":" << tests.size() << ",\"failed\":" << failures
        << ",\"nativeWaitQpcFrequency\":\"" << frequency.QuadPart << "\",\"nativeServiceSamples\":[";
    for (size_t i = 0; i < nativeSamples.size(); ++i)
    {
        if (i) std::cout << ',';
        const auto& sample = nativeSamples[i];
        std::cout << "{\"result\":" << sample.status << ",\"serviceTimer\":" << (sample.timer ? "true" : "false")
            << ",\"serviceTimerArmed\":" << (sample.armed ? "true" : "false")
            << ",\"elapsedQpc\":\"" << sample.ticks << "\"}";
    }
    std::cout << "]}\n";
    return failures ? 1 : 0;
}
