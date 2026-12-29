#pragma once
#include "CaptureCallTiming.h"
#include <windows.h>
#include <array>

namespace aura::transport
{
struct CaptureServiceWaitApi
{
    static HANDLE create() noexcept
    { return CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE); }
    static bool arm(HANDLE timer, DWORD milliseconds) noexcept
    {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(milliseconds) * 10000;
        return SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE;
    }
    static DWORD wait(DWORD count, const HANDLE* events, DWORD milliseconds) noexcept
    { return WaitForMultipleObjects(count, events, FALSE, milliseconds); }
    static DWORD error() noexcept { return GetLastError(); }
    static int64_t tick() noexcept
    { LARGE_INTEGER value{}; return QueryPerformanceCounter(&value) ? value.QuadPart : 0; }
    static void close(HANDLE timer) noexcept { CancelWaitableTimer(timer); CloseHandle(timer); }
};

// One capture-thread owner. A private timer improves loopback service cadence
// without changing global timer resolution or asserting that PCM is available.
// The small API parameter also exercises failure/ownership paths without audio.
template <typename Api = CaptureServiceWaitApi>
class BasicCaptureServiceWait final
{
public:
    struct Failure
    {
        enum class Stage { none, create, arm };
        Stage stage = Stage::none;
        DWORD error = ERROR_SUCCESS;
    };
    struct Result
    {
        DWORD status = WAIT_FAILED;
        DWORD error = ERROR_SUCCESS;
        bool serviceTimer = false;
        bool timerArmed = false; // Included in this wait; not proof of timely expiry.
    };
    explicit BasicCaptureServiceWait(bool loopback) noexcept
    {
        if (loopback)
        {
            timer = Api::create();
            if (!timer) firstFailure = {Failure::Stage::create, Api::error()};
        }
    }
    ~BasicCaptureServiceWait() { disable(); }
    BasicCaptureServiceWait(const BasicCaptureServiceWait&) = delete;
    BasicCaptureServiceWait& operator=(const BasicCaptureServiceWait&) = delete;
    BasicCaptureServiceWait(BasicCaptureServiceWait&&) = delete;
    BasicCaptureServiceWait& operator=(BasicCaptureServiceWait&&) = delete;
    const Failure& failure() const noexcept { return firstFailure; }

    Result wait(DWORD count, const HANDLE* events, DWORD milliseconds, CaptureWaitCalls* calls = nullptr) noexcept
    {
        if (calls) { *calls = {}; calls->timeoutMs = milliseconds; }
        if (!events || count == 0 || count > 3) return {WAIT_FAILED, ERROR_INVALID_PARAMETER, false};
        // Expired progress must be checked immediately, without rearming. A
        // real arm failure disables only this optional timer, once; native
        // event-wait failures still propagate with their original error.
        if (timer && milliseconds)
        {
            if (calls) { calls->arm.called = true; calls->arm.begin = Api::tick(); }
            const bool succeeded = Api::arm(timer, milliseconds);
            // Save the original error BEFORE tick/cleanup can change LastError.
            const auto armError = succeeded ? ERROR_SUCCESS : Api::error();
            if (calls)
            {
                calls->arm.end = Api::tick(); calls->arm.result = succeeded ? 1 : 0;
                calls->armError = armError;
            }
            if (!succeeded)
            {
                firstFailure = {Failure::Stage::arm, armError};
                disable(); // Cleanup may overwrite LastError; the failure is already saved.
            }
        }
        const bool armed = timer && milliseconds;
        std::array<HANDLE, 4> handles{};
        for (DWORD i = 0; i < count; ++i) handles[i] = events[i];
        if (armed) handles[count] = timer;
        // Stop/capture/keep-alive stay first. Retain the original timeout even
        // with the timer; this remains best effort, not a hard deadline.
        if (calls) { calls->nativeWait.called = true; calls->nativeWait.begin = Api::tick(); }
        const auto status = Api::wait(count + (armed ? 1u : 0u), handles.data(), milliseconds);
        const auto error = status == WAIT_FAILED ? Api::error() : ERROR_SUCCESS;
        if (calls)
        {
            calls->nativeWait.end = Api::tick();
            calls->nativeWait.result = static_cast<std::int64_t>(status); // Raw unsigned DWORD, including WAIT_FAILED.
        }
        return {status, error, armed && status == WAIT_OBJECT_0 + count, armed};
    }
private:
    void disable() noexcept
    {
        if (!timer) return;
        Api::close(timer);
        timer = nullptr;
    }
    HANDLE timer = nullptr;
    Failure firstFailure;
};
using CaptureServiceWait = BasicCaptureServiceWait<>;
}
