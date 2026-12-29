#pragma once
#include <windows.h>

namespace aura::transport
{
// One processing-thread owner. Only used when the input ring is empty: it
// neither waits for a render deadline nor changes global timer resolution.
class WorkerIdleWait final
{
public:
    enum class Result { elapsed, timeout, unavailable };
    explicit WorkerIdleWait(bool enabled = true) noexcept
        : timer(enabled ? CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                TIMER_MODIFY_STATE | SYNCHRONIZE) : nullptr) {}
    ~WorkerIdleWait() { disable(); }
    WorkerIdleWait(const WorkerIdleWait&) = delete;
    WorkerIdleWait& operator=(const WorkerIdleWait&) = delete;
    WorkerIdleWait(WorkerIdleWait&&) = delete;
    WorkerIdleWait& operator=(WorkerIdleWait&&) = delete;

    // Unavailable asks the caller to retain its original idle sleep. A timeout
    // already waited: recheck input/stop, retaining the valid timer for the
    // next idle iteration. A missed signal is not a failed timer; permanently
    // disable only an actual API failure to avoid retry spinning.
    Result wait() noexcept
    {
        if (!timer) return Result::unavailable;
        LARGE_INTEGER due{};
        due.QuadPart = -10000; // Relative 1 ms, matching the old requested wait.
        if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
        {
            disable();
            return Result::unavailable;
        }
        const DWORD status = WaitForSingleObject(timer, 10);
        if (status == WAIT_OBJECT_0) return Result::elapsed;
        if (status == WAIT_TIMEOUT) return Result::timeout;
        disable();
        return Result::unavailable;
    }
private:
    void disable() noexcept
    {
        if (!timer) return;
        CancelWaitableTimer(timer);
        CloseHandle(timer);
        timer = nullptr;
    }
    HANDLE timer = nullptr;
};
}
