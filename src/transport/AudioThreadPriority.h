#pragma once
#include <windows.h>
#include <avrt.h>

namespace aura::transport
{
// Construct and destroy on the audio thread. Never promotes the process or
// changes system scheduler settings. Callers retain their own registration
// failure policy; MMCSS is assistance, not a deadline guarantee.
class AudioThreadPriority final
{
public:
    // Optional diagnostics are only read after the owning thread has exited.
    struct Result
    {
        DWORD threadId = 0, registrationError = 0, revertError = 0;
        bool registered = false, reverted = false;
    };
    explicit AudioThreadPriority(Result* result = nullptr) noexcept : observation(result)
    {
        DWORD index = 0;
        task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &index);
        error = task ? ERROR_SUCCESS : GetLastError();
        if (observation)
            *observation = {GetCurrentThreadId(), error, ERROR_SUCCESS, task != nullptr, false};
    }
    ~AudioThreadPriority()
    {
        if (!task) return;
        const bool reverted = AvRevertMmThreadCharacteristics(task) != FALSE;
        const DWORD revertError = reverted ? ERROR_SUCCESS : GetLastError();
        if (observation)
        {
            observation->revertError = revertError;
            observation->reverted = reverted;
        }
    }
    AudioThreadPriority(const AudioThreadPriority&) = delete;
    AudioThreadPriority& operator=(const AudioThreadPriority&) = delete;
    AudioThreadPriority(AudioThreadPriority&&) = delete;
    AudioThreadPriority& operator=(AudioThreadPriority&&) = delete;
    bool registered() const noexcept { return task != nullptr; }
    DWORD registrationError() const noexcept { return error; }
    bool requestRelativePriority(AVRT_PRIORITY priority) noexcept
    {
        if (!task) { priorityError = error ? error : ERROR_INVALID_HANDLE; return false; }
        if (AvSetMmThreadPriority(task, priority)) { priorityError = ERROR_SUCCESS; return true; }
        priorityError = GetLastError();
        if (!priorityError) priorityError = ERROR_GEN_FAILURE;
        return false;
    }
    DWORD relativePriorityError() const noexcept { return priorityError; }
private:
    HANDLE task = nullptr;
    DWORD error = ERROR_SUCCESS;
    DWORD priorityError = ERROR_SUCCESS;
    Result* observation = nullptr;
};
}
