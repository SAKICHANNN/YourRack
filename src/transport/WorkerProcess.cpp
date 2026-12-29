#include "WorkerProcess.h"
#include "WorkerInputReady.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <new>
#include <objbase.h>

namespace aura::transport
{
namespace
{
std::wstring quoteArgument(const std::wstring& argument)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : argument)
    {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'\"' ? slashes * 2 + 1 : slashes, L'\\');
        result += c; slashes = 0;
    }
    result.append(slashes * 2, L'\\'); result += L'\"';
    return result;
}
bool absoluteFile(const std::wstring& path)
{
    if (path.empty() || path.find(L'\0') != std::wstring::npos || !std::filesystem::path(path).is_absolute()) return false;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}
}
WorkerProcess::~WorkerProcess()
{
    stop();
    // Last resort on an OS cleanup error: closing our own kill-on-close job
    // cannot target an unrelated process. Do not unmap before the retained
    // process barrier: in that exceptional failure path the channel remains
    // alive until the host exits. Explicit stop exposes the incomplete cleanup.
    closeHandles(info.retainedProcessesExited && info.jobSnapshotsComplete);
}
std::wstring WorkerProcess::uniqueLocalName(const wchar_t* prefix)
{
    if (!prefix || !*prefix) return {};
    GUID id{}; wchar_t guid[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, 40)) return {};
    return L"Local\\" + std::wstring(prefix) + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" + guid;
}
bool WorkerProcess::fail(DWORD error) noexcept
{
    // First failure remains the cause, including across stop and later polls.
    if (!info.winError) info.winError = error ? error : ERROR_GEN_FAILURE;
    info.phase = Phase::failed; return false;
}
void WorkerProcess::cleanupFailure(DWORD error) noexcept
{
    if (!info.cleanupError) info.cleanupError = error ? error : ERROR_GEN_FAILURE;
}
bool WorkerProcess::closeHandles(bool releaseChannel) noexcept
{
    bool ok = true;
    auto close = [&](HANDLE& handle)
    {
        if (!handle) return;
        if (CloseHandle(handle)) handle = nullptr;
        else { cleanupFailure(GetLastError()); ok = false; }
    };
    for (auto& child : descendants) close(child.handle);
    descendants.erase(std::remove_if(descendants.begin(), descendants.end(),
        [](const RetainedProcess& child) { return !child.handle; }), descendants.end());
    close(job); close(process);
    if (releaseChannel && shared)
    {
        if (UnmapViewOfFile(shared)) shared = nullptr;
        else { cleanupFailure(GetLastError()); ok = false; }
    }
    if (releaseChannel) { close(mappingHandle); close(inputReady); }
    if (!process) assigned = false;
    return ok;
}
bool WorkerProcess::jobEmpty() noexcept
{
    if (!job || !assigned) return true;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr))
    { cleanupFailure(GetLastError()); return false; }
    return accounting.ActiveProcesses == 0;
}
bool WorkerProcess::retainJobProcesses() noexcept
{
    if (!job || !assigned) return true;
    // A verification bound, not a process creation limit. Capture before stop
    // and again before force: an active count alone can reach zero before a
    // descendant's kernel process HANDLE becomes signaled.
    std::array<DWORD, maximumRetainedProcesses> ids{};
    DWORD count = 0;
    auto incomplete = [&](DWORD error)
    {
        info.jobSnapshotsComplete = false; cleanupFailure(error); return false;
    };
    const DWORD queryError = queryJobProcessIds(ids.data(), static_cast<DWORD>(ids.size()), count);
    if (queryError) return incomplete(queryError);
    const auto deadline = GetTickCount64() + 250;
    for (DWORD i = 0; i < count; ++i)
    {
        if (GetTickCount64() >= deadline) return incomplete(ERROR_TIMEOUT);
        const DWORD id = ids[i];
        if (id == info.processId || std::any_of(descendants.begin(), descendants.end(),
            [id](const RetainedProcess& child) { return child.id == id; })) continue;
        HANDLE candidate = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (!candidate) return incomplete(GetLastError());
        bool member = false;
        const DWORD error = queryJobMembership(candidate, member);
        if (error || !member || descendants.size() >= maximumRetainedProcesses)
        {
            // PID reuse must never grant ownership. This handle is used only
            // for membership verification and waiting, never PID termination.
            if (!CloseHandle(candidate)) cleanupFailure(GetLastError());
            return incomplete(error ? error : !member ? ERROR_INVALID_DATA : ERROR_MORE_DATA);
        }
        try { descendants.push_back({id, candidate}); }
        catch (const std::bad_alloc&)
        {
            if (!CloseHandle(candidate)) cleanupFailure(GetLastError());
            return incomplete(ERROR_NOT_ENOUGH_MEMORY);
        }
        info.retainedDescendants = static_cast<DWORD>(descendants.size());
        if (info.retainedIdentityCount < info.retainedProcessIds.size())
            info.retainedProcessIds[info.retainedIdentityCount++] = id;
        else info.retainedIdentitiesTruncated = true;
    }
    // Job termination still targets its entire membership, but these snapshots
    // cannot prove HANDLE signaling for a transient spawn/exit between them.
    // This bounded owner is not a creation monitor or security sandbox.
    return true;
}
bool WorkerProcess::waitForOwnedProcesses(ULONGLONG deadline) noexcept
{
    auto serviceSentMessages = []
    {
        MSG message{};
        // Peek dispatches pending cross-thread sent messages itself. Do not
        // remove or dispatch queued input, timers, quit or JUCE callbacks.
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    };
    auto waitFor = [&](HANDLE handle)
    {
        if (!handle) return true;
        for (;;)
        {
            // Only the retained kernel HANDLE proves exit, including at an
            // expired deadline. Message traffic never starts a fresh budget.
            const DWORD observed = WaitForSingleObject(handle, 0);
            if (observed == WAIT_OBJECT_0) return true;
            if (observed == WAIT_FAILED) { cleanupFailure(GetLastError()); return false; }
            const auto now = GetTickCount64();
            if (now >= deadline) return false;
            const DWORD wait = MsgWaitForMultipleObjectsEx(1, &handle, static_cast<DWORD>(deadline - now),
                QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
            if (wait == WAIT_OBJECT_0) return true;
            if (wait == WAIT_OBJECT_0 + 1) { serviceSentMessages(); continue; }
            if (wait == WAIT_FAILED) cleanupFailure(GetLastError());
            else if (wait != WAIT_TIMEOUT) cleanupFailure(ERROR_INVALID_DATA);
            return false;
        }
    };
    bool signaled = waitFor(process);
    for (const auto& child : descendants)
        if (!waitFor(child.handle)) signaled = false;
    info.retainedProcessesExited = signaled;
    if (!signaled) return false;
    // Process HANDLEs are the exit barrier; accounting is an additional check.
    // A job HANDLE has no general TerminateJobObject completion wait contract.
    bool empty = jobEmpty();
    while (!empty && !info.cleanupError)
    {
        const auto now = GetTickCount64();
        if (now >= deadline) break;
        const DWORD wait = MsgWaitForMultipleObjectsEx(0, nullptr,
            static_cast<DWORD>(std::min<ULONGLONG>(1, deadline - now)), QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0) serviceSentMessages();
        else if (wait == WAIT_FAILED) cleanupFailure(GetLastError());
        else if (wait != WAIT_TIMEOUT) cleanupFailure(ERROR_INVALID_DATA);
        empty = jobEmpty();
    }
    return empty;
}
DWORD WorkerProcess::queryJobMembership(HANDLE candidate, bool& member) const noexcept
{
    member = false;
    if (!job || !candidate) return ERROR_INVALID_HANDLE;
    BOOL belongs = FALSE;
    if (!IsProcessInJob(candidate, job, &belongs)) return GetLastError();
    member = belongs != FALSE;
    return ERROR_SUCCESS;
}
DWORD WorkerProcess::queryJobProcessIds(DWORD* ids, DWORD identityCapacity, DWORD& count) const noexcept
{
    count = 0;
    if (!job) return ERROR_INVALID_HANDLE;
    if (!ids || !identityCapacity || identityCapacity > maximumRetainedProcesses) return ERROR_INVALID_PARAMETER;
    constexpr size_t maximumBytes = offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList)
        + maximumRetainedProcesses * sizeof(ULONG_PTR);
    std::array<ULONG_PTR, (maximumBytes + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR)> storage{};
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(storage.data());
    const DWORD bytes = static_cast<DWORD>(offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList)
        + identityCapacity * sizeof(ULONG_PTR));
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, bytes, nullptr))
        return GetLastError();
    if (list->NumberOfProcessIdsInList > identityCapacity
        || list->NumberOfProcessIdsInList != list->NumberOfAssignedProcesses) return ERROR_MORE_DATA;
    count = list->NumberOfProcessIdsInList;
    for (DWORD i = 0; i < count; ++i)
    {
        const ULONG_PTR value = list->ProcessIdList[i];
        if (!value || value > MAXDWORD) { count = 0; return ERROR_INVALID_DATA; }
        ids[i] = static_cast<DWORD>(value);
    }
    return ERROR_SUCCESS;
}
void WorkerProcess::captureInitializationError()
{
    if (!initializationCaptured && shared)
    {
        info.initializationError.assign(shared->initializationError,
            std::find(std::begin(shared->initializationError), std::end(shared->initializationError), '\0'));
        initializationCaptured = true;
    }
}
bool WorkerProcess::launch(const std::wstring& exe, const std::wstring& session, Kind kind, DWORD limit,
                           const std::wstring& snapshot, uint32_t sampleRate)
{
    // Reject a repeated launch without modifying the existing owner's state.
    if (process || shared || mappingHandle || inputReady || job || !descendants.empty()) return false;
    info = {}; name.clear(); initializationCaptured = false; assigned = false; requestedSampleRate = 0;
    if ((kind != Kind::graph && kind != Kind::fixtureProbe) || !absoluteFile(exe)
        || (kind == Kind::graph && !absoluteFile(session)) || limit == 0 || limit > 120000 || !supportedSampleRate(sampleRate)
        || (!snapshot.empty() && (kind != Kind::graph || !std::filesystem::path(snapshot).is_absolute()
            || snapshot.find(L'\0') != std::wstring::npos)))
        return fail(ERROR_INVALID_PARAMETER);
    if (kind == Kind::graph)
    {
        std::error_code error;
        const auto size = std::filesystem::file_size(session, error);
        if (error || !size || size > 32 * 1024 * 1024) return fail(ERROR_FILE_INVALID);
    }
    requestedSampleRate = sampleRate;
    name = uniqueLocalName(L"AuraDsp");
    if (name.empty()) return fail(ERROR_GEN_FAILURE);
    mappingHandle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name.c_str());
    if (!mappingHandle) return fail(GetLastError());
    info.cleanupComplete = false;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    { closeHandles(); info.cleanupComplete = !mappingHandle; return fail(ERROR_ALREADY_EXISTS); }
    shared = static_cast<Shared*>(MapViewOfFile(mappingHandle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!shared) { const DWORD error = GetLastError(); closeHandles(); info.cleanupComplete = !mappingHandle; return fail(error); }
    new (shared) Shared{}; shared->ownerPid = GetCurrentProcessId(); shared->sampleRate = requestedSampleRate;
    const auto readyName = workerInputReadyName(name);
    inputReady = CreateEventW(nullptr, FALSE, FALSE, readyName.c_str());
    const DWORD readyError = GetLastError();
    if (!inputReady || readyError == ERROR_ALREADY_EXISTS)
    {
        closeHandles(); info.cleanupComplete = !mappingHandle && !shared && !inputReady && !info.cleanupError;
        return fail(readyError ? readyError : ERROR_GEN_FAILURE);
    }
    job = CreateJobObjectW(nullptr, nullptr); // Unnamed and non-inheritable.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    { const DWORD error = GetLastError(); closeHandles(); info.cleanupComplete = !job && !mappingHandle && !shared && !inputReady && !info.cleanupError; return fail(error); }
    auto command = quoteArgument(exe);
    if (kind == Kind::graph) command += L" --dsp-worker";
    command += L" " + quoteArgument(name);
    if (kind == Kind::graph) command += L" " + quoteArgument(session);
    if (!snapshot.empty()) command += L" " + quoteArgument(snapshot);
    if (command.size() >= 32767)
    { closeHandles(); info.cleanupComplete = !job && !mappingHandle && !shared && !inputReady && !info.cleanupError; return fail(ERROR_INVALID_PARAMETER); }
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &child))
    { const DWORD error = GetLastError(); closeHandles(); info.cleanupComplete = !job && !mappingHandle && !shared && !inputReady && !info.cleanupError; return fail(error); }
    process = child.hProcess; info.processId = child.dwProcessId; info.retainedProcessesExited = false;
    assigned = AssignProcessToJobObject(job, process) != FALSE;
    const DWORD assignError = assigned ? ERROR_SUCCESS : GetLastError();
    const bool resumed = assigned && ResumeThread(child.hThread) != static_cast<DWORD>(-1);
    const DWORD error = assigned ? (resumed ? ERROR_SUCCESS : GetLastError()) : assignError;
    if (!CloseHandle(child.hThread)) cleanupFailure(GetLastError());
    if (!resumed)
    {
        fail(error);
        // The sole exception to job termination is our never-resumed child,
        // whose job assignment failed. Its exact CreateProcess HANDLE owns it.
        stop(0);
        info.phase = Phase::failed;
        return false;
    }
    launched = GetTickCount64(); startupLimit = limit;
    info.phase = Phase::starting; return true;
}
WorkerProcess::Snapshot WorkerProcess::poll()
{
    if (!process || info.phase == Phase::stopped) return info;
    const DWORD wait = WaitForSingleObject(process, 0);
    const DWORD waitError = wait == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    // Acquire publication before reading any worker-written metadata.
    const auto ready = shared ? acquire(shared->ready) : 0;
    if (!shared || shared->signature != magic || shared->protocol != version || shared->bytes != sizeof(Shared)
        || shared->ownerPid != GetCurrentProcessId() || ready > 2 || shared->sampleRate != requestedSampleRate
        || (ready == 1 && !validPreparedContract(preparedContract(*shared)))
        || (info.sampleRate != 0 && preparedContract(*shared) != preparedAck))
        fail(ERROR_INVALID_DATA);
    else if (ready == 2)
    {
        captureInitializationError();
        fail(info.phase == Phase::starting ? ERROR_DLL_INIT_FAILED : ERROR_PROCESS_ABORTED);
    }
    else if (info.phase == Phase::starting)
    {
        // The control thread must observe readiness within this deadline.
        // A late poll cannot promote an unobserved startup to success.
        if (GetTickCount64() - launched >= startupLimit) fail(ERROR_TIMEOUT);
        else if (ready == 1)
        {
            if (shared->latencySamples > 262144) fail(ERROR_INVALID_DATA);
            else
            {
                preparedAck = preparedContract(*shared);
                info.latencyFrames = preparedAck.latencySamples; info.sampleRate = preparedAck.preparedSampleRate;
                info.historyKind = preparedAck.historyKind; info.historySamples = preparedAck.historySamples;
                info.warmupCoverageSamples = preparedAck.warmupCoverageSamples; info.phase = Phase::ready;
            }
        }
    }
    else if (info.phase == Phase::ready && ready != 1) fail(ERROR_BROKEN_PIPE);
    if (wait == WAIT_FAILED) fail(waitError);
    else if (wait == WAIT_OBJECT_0)
    {
        DWORD code = 0;
        info.exitCodeValid = GetExitCodeProcess(process, &code) != FALSE;
        if (info.exitCodeValid) info.exitCode = code;
        fail(ERROR_BROKEN_PIPE);
        // 259 is a valid terminal exit code: only HANDLE wait proves liveness.
    }
    return info;
}
bool WorkerProcess::stop(DWORD grace)
{
    return stopImpl(grace, StopReason::normal);
}
bool WorkerProcess::retireAfterHandoff()
{
    return stopImpl(defaultStopGrace, StopReason::retiredAfterHandoff);
}
bool WorkerProcess::stopImpl(DWORD grace, StopReason reason)
{
    // Sent-message callbacks may synchronously attempt another stop. They must
    // not close/unmap HANDLEs while the outer exact-process wait still uses them.
    if (stopping) return false;
    stopping = true;
    struct StopGuard { bool& active; ~StopGuard() { active = false; } } guard{stopping};
    if (grace > 10000) grace = 10000;
    // Observe an already-failed child before requesting cooperative shutdown.
    // A deliberate stop is not allowed to erase ready2, crash or exit259.
    if (process) poll();
    retainJobProcesses();
    if (shared) InterlockedExchange(&shared->stop, static_cast<LONG>(reason));
    if (inputReady && !SetEvent(inputReady)) cleanupFailure(GetLastError());
    bool exited = true;
    if (process)
    {
        exited = waitForOwnedProcesses(GetTickCount64() + grace);
        if (!exited)
        {
            // Capture children created during grace before asynchronous kill.
            // Retain earlier handles even if they are no longer in the list.
            retainJobProcesses();
            info.forced = true;
            const BOOL terminated = assigned ? TerminateJobObject(job, 99) : TerminateProcess(process, 99);
            if (!terminated) cleanupFailure(GetLastError());
            exited = waitForOwnedProcesses(GetTickCount64() + 1000);
        }
        if (!exited) cleanupFailure(ERROR_TIMEOUT);
        DWORD code = 0;
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0)
        {
            info.exitCodeValid = GetExitCodeProcess(process, &code) != FALSE;
            if (info.exitCodeValid) info.exitCode = code;
            else cleanupFailure(GetLastError());
        }
    }
    // A worker can publish failure during grace. Do not treat its expected
    // ready=0 after our stop as failure, but retain ready2 before unmapping.
    if (shared)
    {
        const auto publication = acquire(shared->ready);
        if (shared->signature != magic || shared->protocol != version || shared->bytes != sizeof(Shared)
            || shared->ownerPid != GetCurrentProcessId() || publication > 2 || shared->sampleRate != requestedSampleRate
            || (publication == 1 && !validPreparedContract(preparedContract(*shared)))
            || (info.sampleRate != 0 && preparedContract(*shared) != preparedAck)) fail(ERROR_INVALID_DATA);
        else if (publication == 2)
        {
            captureInitializationError();
            fail(info.phase == Phase::starting ? ERROR_DLL_INIT_FAILED : ERROR_PROCESS_ABORTED);
        }
    }
    if (info.exitCodeValid && info.exitCode != 0 && !info.forced) fail(ERROR_PROCESS_ABORTED);
    // If termination cannot be verified, retain ownership for a later stop.
    // The caller still must stop backend callbacks before any unmapping.
    if (exited) closeHandles(info.jobSnapshotsComplete);
    info.cleanupComplete = exited && !process && !job && descendants.empty() && !shared && !mappingHandle && !inputReady && !info.cleanupError;
    if (info.cleanupComplete) info.phase = Phase::stopped;
    else fail(info.cleanupError);
    return info.cleanupComplete;
}
}
