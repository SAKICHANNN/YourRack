#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "transport/WasapiStartup.h"
#include "transport/ClockBridge.h"
#include "transport/CaptureRetention.h"
#include "transport/WasapiSessionDisconnect.h"
#include "transport/WasapiRenderBuffer.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
struct Event
{
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~Event() { if (handle) CloseHandle(handle); }
    Event() = default;
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
};

struct Report
{
    std::vector<std::pair<std::string, bool>> cases;
    uint64_t delayedRenderMilliseconds = 0, publishedFrames = 0;
    void check(std::string name, bool passed) { cases.emplace_back(std::move(name), passed); }
};

// No endpoint is opened: this peer models COM registration ownership and
// invokes notifications directly. It cannot prove Windows emitted a callback.
class SessionPeer final : public IAudioSessionControl
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override
    { if (!out) return E_POINTER; *out = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { return --references; }
    HRESULT STDMETHODCALLTYPE GetState(AudioSessionState*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDisplayName(LPWSTR*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetDisplayName(LPCWSTR, LPCGUID) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIconPath(LPWSTR*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetIconPath(LPCWSTR, LPCGUID) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetGroupingParam(GUID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetGroupingParam(LPCGUID, LPCGUID) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RegisterAudioSessionNotification(IAudioSessionEvents* value) override
    {
        ++registrations;
        if (FAILED(registerResult)) return registerResult;
        callback = value; callback->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnregisterAudioSessionNotification(IAudioSessionEvents* value) override
    {
        ++unregistrations;
        if (FAILED(unregisterResult)) return unregisterResult;
        if (value != callback) return E_INVALIDARG;
        callback->Release(); callback = nullptr; return S_OK;
    }
    ULONG references = 1;
    unsigned registrations = 0, unregistrations = 0;
    HRESULT registerResult = S_OK, unregisterResult = S_OK;
    IAudioSessionEvents* callback = nullptr;
};

void disconnectContracts(Report& report)
{
    struct TimeoutPeer
    {
        HRESULT result = S_OK; unsigned queries = 0;
        HRESULT GetCurrentPadding(UINT32* value) { ++queries; *value = 123; return result; }
    } peer;
    for (const auto result : {S_OK, E_FAIL})
    {
        peer.result = result;
        report.check("successful or unrelated padding error cannot fabricate device loss",
            aura::transport::classifyWasapiWaitTimeout(peer) == HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    }
    for (const auto result : {AUDCLNT_E_DEVICE_INVALIDATED, AUDCLNT_E_RESOURCES_INVALIDATED, AUDCLNT_E_SERVICE_NOT_RUNNING})
    {
        peer.result = result;
        report.check("original client explicit invalidation or service shutdown survives timeout classification",
            aura::transport::classifyWasapiWaitTimeout(peer) == result);
    }
    report.check("each expired wait performs only one padding query", peer.queries == 5);
    Event event;
    SessionPeer session;
    {
        aura::transport::WasapiSessionDisconnect monitor;
        const auto hr = monitor.attach(&session, event.handle);
        report.check("session monitor owns control and registered callback", hr == S_OK
            && session.callback && session.references == 2 && monitor.error() == S_OK);
        if (FAILED(hr) || !session.callback) return;
        session.callback->OnStateChanged(AudioSessionStateInactive);
        session.callback->OnDisplayNameChanged(L"renamed", nullptr);
        report.check("ordinary session metadata or inactivity does not fabricate disconnection", monitor.error() == S_OK
            && WaitForSingleObject(event.handle, 0) == WAIT_TIMEOUT);
        session.callback->OnSessionDisconnected(DisconnectReasonDeviceRemoval);
        session.callback->OnSessionDisconnected(DisconnectReasonServerShutdown);
        session.callback->OnSessionDisconnected(DisconnectReasonExclusiveModeOverride);
        session.callback->OnSessionDisconnected(DisconnectReasonSessionLogoff);
        session.callback->OnSessionDisconnected(DisconnectReasonSessionDisconnected);
        report.check("device removal remains the first error after service shutdown", monitor.error() == AUDCLNT_E_DEVICE_INVALIDATED);
        report.check("device removal publishes exact invalidation and wakes owner", monitor.error() == AUDCLNT_E_DEVICE_INVALIDATED
            && WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        report.check("session monitor refuses repeated attachment", monitor.attach(&session, event.handle) == E_UNEXPECTED
            && session.registrations == 1);
    }
    report.check("session callback unregisters before releasing control", !session.callback
        && session.references == 1 && session.unregistrations == 1);
    for (const auto reason : {DisconnectReasonSessionLogoff, DisconnectReasonSessionDisconnected})
    {
        ResetEvent(event.handle);
        aura::transport::WasapiSessionDisconnect monitor;
        const auto hr = monitor.attach(&session, event.handle);
        if (SUCCEEDED(hr)) session.callback->OnSessionDisconnected(reason);
        report.check("explicit session closure maps to internal cancellation rather than device loss", hr == S_OK
            && monitor.error() == E_ABORT);
        report.check("explicit session closure wakes the owner without waiting for timeout", hr == S_OK
            && WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        if (SUCCEEDED(hr))
        {
            ResetEvent(event.handle);
            session.callback->OnSessionDisconnected(DisconnectReasonDeviceRemoval);
            session.callback->OnSessionDisconnected(DisconnectReasonServerShutdown);
            session.callback->OnSessionDisconnected(DisconnectReasonExclusiveModeOverride);
            report.check("session closure remains first mapped fault after later endpoint events", monitor.error() == E_ABORT);
            report.check("later endpoint events still wake a cancelled session owner", WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        }
    }
    ResetEvent(event.handle);
    {
        aura::transport::WasapiSessionDisconnect monitor;
        const auto hr = monitor.attach(&session, event.handle);
        if (SUCCEEDED(hr)) session.callback->OnSessionDisconnected(DisconnectReasonFormatChanged);
        report.check("format change wakes its owner with a distinct error", hr == S_OK
            && monitor.error() == aura::transport::wasapiSessionFormatChanged && WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        if (SUCCEEDED(hr)) session.callback->OnSessionDisconnected(DisconnectReasonDeviceRemoval);
        report.check("later endpoint removal cannot overwrite a first format change", hr == S_OK
            && monitor.error() == aura::transport::wasapiSessionFormatChanged);
    }
    ResetEvent(event.handle);
    {
        aura::transport::WasapiSessionDisconnect monitor;
        const auto hr = monitor.attach(&session, event.handle);
        if (SUCCEEDED(hr)) session.callback->OnSessionDisconnected(DisconnectReasonServerShutdown);
        report.check("service shutdown publishes its distinct HRESULT", hr == S_OK && monitor.error() == AUDCLNT_E_SERVICE_NOT_RUNNING);
        report.check("service shutdown signals owning stream without waiting for timeout", hr == S_OK
            && WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        if (SUCCEEDED(hr))
        {
            ResetEvent(event.handle);
            session.callback->OnSessionDisconnected(DisconnectReasonDeviceRemoval);
            session.callback->OnSessionDisconnected(DisconnectReasonFormatChanged);
            report.check("service shutdown remains first error after later device notifications", monitor.error() == AUDCLNT_E_SERVICE_NOT_RUNNING);
            report.check("later valid notifications still wake the owning stream", WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        }
    }
    ResetEvent(event.handle);
    {
        aura::transport::WasapiSessionDisconnect monitor;
        const auto hr = monitor.attach(&session, event.handle);
        if (SUCCEEDED(hr)) session.callback->OnSessionDisconnected(DisconnectReasonExclusiveModeOverride);
        report.check("exclusive takeover publishes occupied rather than device loss", hr == S_OK
            && monitor.error() == AUDCLNT_E_DEVICE_IN_USE);
        report.check("exclusive takeover wakes owning stream immediately", hr == S_OK
            && WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        if (SUCCEEDED(hr))
        {
            ResetEvent(event.handle);
            session.callback->OnSessionDisconnected(DisconnectReasonDeviceRemoval);
            session.callback->OnSessionDisconnected(DisconnectReasonServerShutdown);
            report.check("known exclusive takeover remains first error after later notifications", monitor.error() == AUDCLNT_E_DEVICE_IN_USE
                && WaitForSingleObject(event.handle, 0) == WAIT_OBJECT_0);
        }
    }
    session.registerResult = E_FAIL;
    {
        aura::transport::WasapiSessionDisconnect monitor;
        report.check("optional registration failure preserves ordinary wait semantics", monitor.attach(&session,event.handle) == E_FAIL
            && monitor.error() == S_OK && !session.callback && session.references == 1);
    }
    session.registerResult = S_OK;
    session.unregisterResult = E_FAIL;
    ResetEvent(event.handle);
    {
        aura::transport::WasapiSessionDisconnect monitor;
        report.check("failed-unregister test registration succeeds", monitor.attach(&session,event.handle) == S_OK);
    }
    if (session.callback) { session.callback->OnSessionDisconnected(DisconnectReasonDeviceRemoval); session.callback->OnSessionDisconnected(DisconnectReasonServerShutdown); }
    report.check("failed unregister retains inert safe callback", session.callback && session.references == 2
        && WaitForSingleObject(event.handle, 0) == WAIT_TIMEOUT);
    // Simulate process-lifetime reclamation without leaking this controlled peer.
    if (session.callback) { session.callback->Release(); session.callback = nullptr; }
    session.Release();
}

void exclusiveRenderRetryContracts(Report& report)
{
    using aura::transport::retryExclusiveRenderBuffer;
    Event stop, ready;
    if (!stop.handle || !ready.handle)
    {
        report.check("exclusive retry event setup", false);
        return;
    }
    unsigned acquires = 0;
    HRESULT next = S_OK;
    uint32_t observedWait = UINT32_MAX;
    const auto acquired = [&]() noexcept { ++acquires; return next; };
    const auto allowed = []() noexcept { return true; };
    const auto retry = [&]() noexcept
    { return retryExclusiveRenderBuffer(stop.handle, ready.handle, 2, allowed, acquired, &observedWait); };

    report.check("exclusive retry without a device event preserves the buffer failure",
        retry() == AUDCLNT_E_BUFFER_ERROR && acquires == 0 && observedWait == WAIT_TIMEOUT);
    SetEvent(ready.handle);
    report.check("one new exclusive device event allows one acquisition",
        retry() == S_OK && acquires == 1 && observedWait == WAIT_OBJECT_0 + 1);
    next = AUDCLNT_E_BUFFER_ERROR;
    report.check("repeated exclusive unavailability does not get a third attempt",
        retry() == AUDCLNT_E_BUFFER_ERROR && acquires == 2);
    next = AUDCLNT_E_DEVICE_INVALIDATED;
    report.check("the next native invalidation still reaches output recovery",
        retry() == AUDCLNT_E_DEVICE_INVALIDATED && acquires == 3);

    SetEvent(stop.handle);
    report.check("simultaneous stop wins over a pending exclusive buffer",
        retry() == S_FALSE && acquires == 3 && observedWait == WAIT_OBJECT_0);
    ResetEvent(stop.handle);
    unsigned checks = 0;
    const auto changed = [&]() noexcept { return ++checks == 1; };
    report.check("a new drain or fault during the wait vetoes acquisition",
        retryExclusiveRenderBuffer(stop.handle, ready.handle, 2, changed, acquired, nullptr)
            == AUDCLNT_E_BUFFER_ERROR && checks == 2 && acquires == 3);
    observedWait = UINT32_MAX;
    report.check("an ineligible path does not wait or get the buffer again",
        retryExclusiveRenderBuffer(stop.handle, ready.handle, 2,
            []() noexcept { return false; }, acquired, &observedWait)
            == AUDCLNT_E_BUFFER_ERROR && observedWait == UINT32_MAX && acquires == 3);
}

// This models the capture thread's production gate with the actual startup
// helper and ClockBridge. The peer event represents render Start completion;
// no WASAPI client or audio endpoint is constructed by this test.
void delayedRender(Report& report)
{
    Event stop, peer, entered, done;
    const bool events = stop.handle && peer.handle && entered.handle && done.handle;
    if (!events) { report.check("delayed-render event creation", false); return; }
    aura::ClockBridge bridge;
    const bool prepared = bridge.prepare(48000, 48000, 8192, 2048, false);
    if (!prepared) { report.check("capture source queue preparation", false); return; }
    std::array<float, 2048> left{}, right{};
    left.fill(.125f); right.fill(-.25f);
    const float* input[2]{left.data(), right.data()};
    std::atomic<bool> renderStarted{false}, pushed{false};
    std::atomic<HRESULT> result{E_PENDING};
    std::thread capture([&]
    {
        SetEvent(entered.handle);
        const auto hr = aura::waitForStartupPeer(stop.handle, peer.handle, renderStarted, 3000);
        result.store(hr, std::memory_order_release);
        if (SUCCEEDED(hr)) pushed.store(bridge.push(input, 2048), std::memory_order_release);
        SetEvent(done.handle);
    });
    const bool waiting = WaitForSingleObject(entered.handle, 2000) == WAIT_OBJECT_0;
    const auto begin = GetTickCount64();
    const auto delayed = waiting ? WaitForSingleObject(done.handle, 750) : WAIT_FAILED;
    report.delayedRenderMilliseconds = GetTickCount64() - begin;
    const auto before = bridge.diagnostics();
    report.check("render delay exceeds former 48k FIFO fill interval", delayed == WAIT_TIMEOUT
        && report.delayedRenderMilliseconds >= 700);
    report.check("prepared source publishes no PCM before render starts", before.pushedFrames == 0
        && before.overflows == 0 && before.status == aura::ClockBridge::Status::priming
        && !pushed.load(std::memory_order_acquire));
    renderStarted.store(true, std::memory_order_release);
    const bool released = SetEvent(peer.handle) != FALSE;
    const bool completed = WaitForSingleObject(done.handle, 2000) == WAIT_OBJECT_0;
    if (!completed) SetEvent(stop.handle);
    capture.join();
    const auto after = bridge.diagnostics();
    report.publishedFrames = after.pushedFrames;
    report.check("render-start release permits subsequent real FIFO publication", released && completed
        && result.load(std::memory_order_acquire) == S_OK && pushed.load(std::memory_order_acquire)
        && after.pushedFrames == 2048 && after.overflows == 0);
}

void cancellation(Report& report)
{
    Event stop, capturePreparedEvent, renderStartedEvent, captureEntered, renderEntered, captureDone, renderDone;
    const bool events = stop.handle && capturePreparedEvent.handle && renderStartedEvent.handle
        && captureEntered.handle && renderEntered.handle && captureDone.handle && renderDone.handle;
    if (!events) { report.check("two-waiter cancellation event creation", false); return; }
    std::atomic<bool> capturePrepared{false}, renderStarted{false};
    std::atomic<HRESULT> captureResult{E_PENDING}, renderResult{E_PENDING};
    std::thread capture([&]
    {
        SetEvent(captureEntered.handle);
        captureResult.store(aura::waitForStartupPeer(stop.handle, renderStartedEvent.handle, renderStarted, 3000));
        SetEvent(captureDone.handle);
    });
    std::thread render([&]
    {
        SetEvent(renderEntered.handle);
        renderResult.store(aura::waitForStartupPeer(stop.handle, capturePreparedEvent.handle, capturePrepared, 3000));
        SetEvent(renderDone.handle);
    });
    HANDLE entered[2]{captureEntered.handle, renderEntered.handle};
    const bool waiting = WaitForMultipleObjects(2, entered, TRUE, 2000) == WAIT_OBJECT_0;
    report.check("both startup waiters wait without peer readiness", waiting
        && WaitForSingleObject(captureDone.handle, 0) == WAIT_TIMEOUT
        && WaitForSingleObject(renderDone.handle, 0) == WAIT_TIMEOUT);
    const bool cancelled = SetEvent(stop.handle) != FALSE;
    HANDLE done[2]{captureDone.handle, renderDone.handle};
    const bool completed = WaitForMultipleObjects(2, done, TRUE, 2000) == WAIT_OBJECT_0;
    capture.join(); render.join();
    report.check("stop cancels capture waiting for render", cancelled && completed && captureResult.load() == E_ABORT);
    report.check("stop cancels render waiting for capture preparation", cancelled && completed && renderResult.load() == E_ABORT);
}

void completionContracts(Report& report)
{
    Event stop, peer;
    const bool events = stop.handle && peer.handle;
    if (!events) { report.check("completion-contract event creation", false); return; }
    std::atomic<bool> ready{false};
    const bool failedPeer = SetEvent(peer.handle) != FALSE;
    report.check("peer completion without readiness aborts", failedPeer
        && aura::waitForStartupPeer(stop.handle, peer.handle, ready, 50) == E_ABORT);
    ready.store(true, std::memory_order_release);
    report.check("ready peer completion succeeds", aura::waitForStartupPeer(stop.handle, peer.handle, ready, 50) == S_OK);
    const bool stopped = SetEvent(stop.handle) != FALSE;
    report.check("simultaneous stop and ready completion gives stop precedence", stopped
        && aura::waitForStartupPeer(stop.handle, peer.handle, ready, 50) == E_ABORT);
    const bool reset = ResetEvent(stop.handle) != FALSE && ResetEvent(peer.handle) != FALSE;
    report.check("missing peer completion reports bounded timeout", reset
        && aura::waitForStartupPeer(stop.handle, peer.handle, ready, 20) == HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    report.check("failed Windows wait preserves invalid-handle error",
        aura::waitForStartupPeer(nullptr, peer.handle, ready, 50) == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE));
}

void entryGateContracts(Report& report)
{
    Event stop, gate;
    const bool events = stop.handle && gate.handle;
    if (!events) { report.check("entry-gate event creation", false); return; }
    report.check("ungranted entry permission reports bounded timeout",
        aura::waitForEntryGate(stop.handle, gate.handle, 20) == HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    const bool granted = SetEvent(gate.handle) != FALSE;
    report.check("guardian entry permission releases the wait", granted
        && aura::waitForEntryGate(stop.handle, gate.handle, 50) == S_OK);
    const bool cancelled = SetEvent(stop.handle) != FALSE;
    report.check("stop takes precedence over simultaneously granted entry permission", cancelled
        && aura::waitForEntryGate(stop.handle, gate.handle, 50) == E_ABORT);
    const bool closed = ResetEvent(gate.handle) != FALSE;
    report.check("stop cancels an ungranted entry gate", closed
        && aura::waitForEntryGate(stop.handle, gate.handle, 50) == E_ABORT);
    report.check("entry wait preserves invalid-handle failure",
        aura::waitForEntryGate(nullptr, gate.handle, 50) == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE));
}
}

int main()
{
    Report report;
    for (const auto rate : aura::audioSampleRates) for (const uint32_t target : {1024u,4096u})
    for (int downsample = 0; downsample < (rate > 96000 ? 2 : 1); ++downsample)
    for (const bool idleRecovery : {false, true})
    {
        aura::ClockBridge bridge;
        const auto outputRate = downsample ? 44100u : rate;
        const auto lookahead = aura::ClockBridge::filterLookaheadForRates(rate, outputRate);
        const auto context = " [" + std::to_string(rate) + "->" + std::to_string(outputRate)
            + ", target=" + std::to_string(target) + (idleRecovery ? ", idle recovery]" : "]");
        const bool prepared = bridge.prepare(rate, outputRate, 8192, target, false);
        const auto storage = bridge.diagnostics();
        const auto duration = aura::transport::nativeCaptureDuration100ns(rate, target,
            storage.capacityFrames, uint32_t(storage.filterLookaheadInputFrames), idleRecovery);
        if (lookahead > 0 && target < uint32_t(4 * lookahead))
        {
            report.check("undersized rate-specific target is rejected" + context, !prepared
                && storage.status == aura::ClockBridge::Status::unprepared);
            report.check("rejected target cannot fabricate native retention" + context,
                !duration && !storage.capacityFrames && !storage.targetFrames && !storage.pushedFrames);
            continue;
        }
        const auto nativeFrames = (duration * rate + 9999999ull) / 10000000ull;
        const uint64_t headroom = uint64_t(storage.capacityFrames) - 2 * target - 4 * uint64_t(storage.filterLookaheadInputFrames);
        const auto requestedWindow = uint64_t(rate) / (idleRecovery ? 2 : 4);
        const auto expectedFrames = std::max(uint64_t(target), std::min(requestedWindow, headroom));
        report.check("native retention stays within the prepared rate-specific FIFO headroom" + context, prepared && duration
            && nativeFrames == expectedFrames && nativeFrames <= headroom && bridge.diagnostics().targetFrames == target);
        std::array<float,8192> left{},right{}; left.fill(.125f);right.fill(-.25f);
        const float* channels[2]{left.data(),right.data()};
        uint64_t remaining = 2 * target + nativeFrames; bool accepted = true;
        while (remaining && accepted)
        {
            const auto count = uint32_t(std::min(remaining,uint64_t(8192)));
            accepted = bridge.pushCapturePacket(channels,count,true); remaining -= count;
        }
        report.check("actual bridge accepts retained PCM burst after two target windows without dropping frames" + context, accepted
            && !remaining && bridge.diagnostics().pushedFrames == 2 * target + nativeFrames && !bridge.diagnostics().overflows);
    }
    report.check("invalid retention inputs cannot become a native buffer request",
        !aura::transport::nativeCaptureDuration100ns(12345,1024,16384,128)
        && !aura::transport::nativeCaptureDuration100ns(48000,0,16384,128)
        && !aura::transport::nativeCaptureDuration100ns(48000,1024,2048,128));
    delayedRender(report);
    cancellation(report);
    completionContracts(report);
    entryGateContracts(report);
    disconnectContracts(report);
    exclusiveRenderRetryContracts(report);
    size_t failed = 0;
    std::cout << "{\"audioStreamsStarted\":false,\"hardwareOpened\":false,\"delayedRenderMilliseconds\":"
              << report.delayedRenderMilliseconds << ",\"syntheticPublishedFrames\":" << report.publishedFrames << ",\"cases\":[";
    for (size_t i = 0; i < report.cases.size(); ++i)
    {
        if (i) std::cout << ',';
        std::cout << "{\"name\":\"" << report.cases[i].first << "\",\"passed\":" << (report.cases[i].second ? "true" : "false") << '}';
        failed += !report.cases[i].second;
    }
    std::cout << "],\"count\":" << report.cases.size() << ",\"failed\":" << failed
              << ",\"claimLimit\":\"Windows event/thread and synthetic FIFO contract; no endpoint initialization or playback qualification.\"}\n";
    return failed ? 1 : 0;
}
