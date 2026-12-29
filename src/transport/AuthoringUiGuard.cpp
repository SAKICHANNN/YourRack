#include "AuthoringUiGuard.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <limits>
#include <new>
#include <process.h>
#include <stdlib.h>

namespace aura
{
namespace
{
constexpr size_t maximumProcesses = 4096;
constexpr uint64_t releasedDeadline = std::numeric_limits<uint64_t>::max();
uint64_t creationTime(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
}
AuthoringUiGuard::Result::~Result()
{ for (const auto& child : descendants) if (child.handle) CloseHandle(child.handle); }

struct AuthoringUiGuard::State
{
    HANDLE job = nullptr, process = nullptr, wake = nullptr, unclosedThread = nullptr;
    DWORD freshnessMs = 0;
    std::atomic<uint64_t> deadline{0}, stopDeadline{0};
    std::atomic<DWORD> threadCloseError{0};
    std::atomic<bool> finished{false};
    std::unique_ptr<Result> result = std::make_unique<Result>();
    ~State()
    {
        // Only fallback retries: failures were retained in the published result.
        if (process) CloseHandle(process);
        if (job) CloseHandle(job);
        if (wake) CloseHandle(wake);
        if (unclosedThread) CloseHandle(unclosedThread);
    }
    void closeDuplicate(HANDLE& handle)
    {
        if (!handle) return;
        if (CloseHandle(handle)) handle = nullptr;
        else if (!result->closeError) result->closeError = GetLastError();
    }
    void retainJobProcesses()
    {
        constexpr size_t bytes = offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList)
            + maximumProcesses * sizeof(ULONG_PTR);
        std::array<ULONG_PTR, (bytes + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR)> storage{};
        auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(storage.data());
        auto incomplete = [&](DWORD error)
        { result->snapshotComplete = false; result->snapshotError = error ? error : ERROR_GEN_FAILURE; };
        if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, static_cast<DWORD>(bytes), nullptr))
        { incomplete(GetLastError()); return; }
        if (list->NumberOfProcessIdsInList > maximumProcesses
            || list->NumberOfProcessIdsInList != list->NumberOfAssignedProcesses)
        { incomplete(ERROR_MORE_DATA); return; }
        // An already empty job needs no termination and must not turn a
        // completed save into a forced outcome merely because UI polling paused.
        result->fired = list->NumberOfAssignedProcesses != 0;
        const auto budget = GetTickCount64() + 16;
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i)
        {
            if (GetTickCount64() >= budget) { incomplete(ERROR_TIMEOUT); return; }
            const auto value = list->ProcessIdList[i];
            if (!value || value > MAXDWORD) { incomplete(ERROR_INVALID_DATA); return; }
            const auto pid = static_cast<DWORD>(value);
            if (pid == result->rootPid) continue;
            HANDLE retained = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
            if (!retained) { incomplete(GetLastError()); return; }
            BOOL belongs = FALSE;
            const bool queried = IsProcessInJob(retained, job, &belongs) != FALSE;
            const DWORD error = queried ? ERROR_SUCCESS : GetLastError();
            if (!queried || !belongs)
            {
                if (!CloseHandle(retained) && !result->closeError) result->closeError = GetLastError();
                incomplete(error ? error : ERROR_INVALID_DATA); return;
            }
            // Capacity was reserved before starting the worker; never allocate
            // while a GUI hang needs bounded recovery.
            result->descendants.push_back({pid, retained});
        }
    }
    void run()
    {
        for (;;)
        {
            auto due = deadline.load(std::memory_order_acquire);
            if (due == releasedDeadline) break;
            const auto now = GetTickCount64();
            if (due && now >= due)
            {
                // touch/release and the expiry claim linearize on this atomic.
                // Only the winning background claim can terminate the job.
                if (!deadline.compare_exchange_strong(due, 0, std::memory_order_acq_rel)) continue;
                result->firedAt = now;
                const auto fixedStop = stopDeadline.load(std::memory_order_acquire);
                result->stopDeadline = fixedStop && now >= fixedStop;
                result->fired = true;
                retainJobProcesses();
                if (result->fired && !TerminateJobObject(job, 99)) result->terminationError = GetLastError();
                break;
            }
            const DWORD waited = WaitForSingleObject(wake, 10);
            if (waited == WAIT_FAILED)
            {
                result->snapshotComplete = false; result->snapshotError = GetLastError();
                result->fired = true; result->firedAt = now;
                retainJobProcesses();
                if (result->fired && !TerminateJobObject(job, 99)) result->terminationError = GetLastError();
                break;
            }
        }
        closeDuplicate(process); closeDuplicate(job);
        // No mutable result access occurs after this release. wake remains alive
        // with State so owner requestRelease cannot signal a recycled HANDLE.
        finished.store(true, std::memory_order_release);
    }
    static unsigned __stdcall entry(void* argument)
    {
        std::unique_ptr<std::shared_ptr<State>> retained(static_cast<std::shared_ptr<State>*>(argument));
        const auto shared = *retained; retained.reset(); shared->run(); return 0;
    }
};

AuthoringUiGuard::~AuthoringUiGuard() { requestRelease(); }
bool AuthoringUiGuard::start(HANDLE job, HANDLE process, DWORD rootPid, uint64_t ownerCreated,
                             DWORD uiFreshnessMs, DWORD& error)
{
    error = ERROR_SUCCESS;
    if (state || !job || !process || !rootPid || !ownerCreated || !uiFreshnessMs || uiFreshnessMs > 120000)
    { error = ERROR_INVALID_PARAMETER; return false; }
    BOOL belongs = FALSE;
    if (GetProcessId(process) != rootPid || creationTime(process) != ownerCreated
        || !IsProcessInJob(process, job, &belongs) || !belongs)
    { error = ERROR_INVALID_DATA; return false; }
    std::shared_ptr<State> pending;
    std::shared_ptr<State>* context = nullptr;
    try
    {
        pending = std::make_shared<State>(); pending->result->descendants.reserve(maximumProcesses);
        pending->result->rootPid = rootPid; pending->result->ownerCreated = ownerCreated;
        pending->freshnessMs = uiFreshnessMs;
        if (!DuplicateHandle(GetCurrentProcess(), job, GetCurrentProcess(), &pending->job, 0, FALSE, DUPLICATE_SAME_ACCESS)
            || !DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &pending->process, 0, FALSE, DUPLICATE_SAME_ACCESS))
        { error = GetLastError(); return false; }
        pending->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!pending->wake) { error = GetLastError(); return false; }
        pending->deadline.store(GetTickCount64() + uiFreshnessMs, std::memory_order_release);
        context = new std::shared_ptr<State>(pending);
    }
    catch (const std::bad_alloc&) { error = ERROR_NOT_ENOUGH_MEMORY; return false; }
    // The worker owns C++/CRT objects. _beginthreadex also releases its CRT
    // thread resources when entry returns, without a GUI-thread join.
    HANDLE thread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, &State::entry, context, 0, nullptr));
    if (!thread)
    {
        unsigned long nativeError = 0;
        _get_doserrno(&nativeError);
        error = nativeError ? static_cast<DWORD>(nativeError) : ERROR_NOT_ENOUGH_MEMORY;
        delete context; return false;
    }
    // The worker owns a shared lifetime. Closing its thread HANDLE never waits.
    if (!CloseHandle(thread))
    { pending->unclosedThread = thread; pending->threadCloseError.store(GetLastError(), std::memory_order_release); }
    state = std::move(pending); return true;
}
void AuthoringUiGuard::touch(uint64_t now) noexcept
{
    if (!state) return;
    auto previous = state->deadline.load(std::memory_order_acquire);
    while (previous && previous != releasedDeadline)
    {
        const auto stop = state->stopDeadline.load(std::memory_order_acquire);
        const auto next = stop ? std::min(now + state->freshnessMs, stop) : now + state->freshnessMs;
        if (state->deadline.compare_exchange_weak(previous, next, std::memory_order_acq_rel)) return;
    }
}
void AuthoringUiGuard::armStop(uint64_t stopAt, DWORD stopGraceMs) noexcept
{
    if (!state) return;
    uint64_t empty = 0;
    state->stopDeadline.compare_exchange_strong(empty, stopAt + stopGraceMs, std::memory_order_acq_rel);
    touch(GetTickCount64());
    SetEvent(state->wake);
}
void AuthoringUiGuard::requestRelease() noexcept
{
    if (!state) return;
    auto previous = state->deadline.load(std::memory_order_acquire);
    while (previous && previous != releasedDeadline
        && !state->deadline.compare_exchange_weak(previous, releasedDeadline, std::memory_order_acq_rel)) {}
    SetEvent(state->wake);
}
std::unique_ptr<AuthoringUiGuard::Result> AuthoringUiGuard::takeResult() noexcept
{
    if (!state || !state->finished.load(std::memory_order_acquire)) return {};
    auto result = std::move(state->result);
    if (result && !result->closeError) result->closeError = state->threadCloseError.load(std::memory_order_acquire);
    return result;
}
}
