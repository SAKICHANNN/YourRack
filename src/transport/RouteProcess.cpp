#include "RouteProcess.h"
#include "SystemRoute.h"
#include "AuthoringStatus.h"
#include "SilentPrefillRequest.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <new>
#include <tuple>

namespace aura
{
namespace
{
constexpr DWORD statusLimit = 65536;
constexpr size_t maximumProcesses = 4096;
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
bool integer(const juce::var& value, int64_t minimum, int64_t maximum)
{
    return (value.isInt() || value.isInt64()) && static_cast<juce::int64>(value) >= minimum
        && static_cast<juce::int64>(value) <= maximum;
}
bool preparedStatus(const juce::var& status)
{
    if (!status["phase"].isString() || status["phase"].toString() != "worker-starting" || !integer(status["error"], 0, 0)
        || !integer(status["workerPid"], 1, MAXDWORD) || !integer(status["workerError"], 0, 0)
        || !integer(status["workerPreparedRate"], 1, INT32_MAX)) return false;

    for (const auto* field : {"capturePrepared", "renderArmed", "captureEverStarted", "renderEverStarted", "keepAliveEverStarted"})
        if (!status[field].isBool() || bool(status[field])) return false;
    return true;
}
bool graphIdle(const juce::var& status)
{
    const auto state = status["graphPhase"].toString();
    return state == "idle" || state == "completed" || state == "rejected";
}
std::wstring quote(const juce::String& argument)
{
    std::wstring result = L"\""; size_t slashes = 0;
    for (const wchar_t c : std::wstring(argument.toWideCharPointer()))
    {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        result += c; slashes = 0;
    }
    result.append(slashes * 2, L'\\'); result += L'"'; return result;
}
// On the stop path the shared lock spans validation and signalStop's second
// read. FILE_SHARE_DELETE is absent so a replacement cannot switch roots.
struct StatusReadLock
{
    HANDLE file = INVALID_HANDLE_VALUE; OVERLAPPED overlap{}; bool locked = false;
    explicit StatusReadLock(const juce::File& path)
    {
        file = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
            locked = LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap) != FALSE;
    }
    ~StatusReadLock()
    {
        if (locked) UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};
bool malformedStatus(HANDLE file, const juce::String& error)
{
    if (error.isEmpty() || error == "Status file unavailable." || error == "Status file busy; retry.") return false;
    LARGE_INTEGER size{};
    // CREATE_NEW may precede the first publication. The watchdog bounds this case.
    return !(error == "Invalid status size." && GetFileSizeEx(file, &size) && size.QuadPart == 0);
}
}
struct RouteProcess::ActiveStatusRead
{
    enum class Stage { queued, reading, released, finished };
    juce::File path;
    std::shared_ptr<const juce::MemoryBlock> previous;
    juce::var status;
    juce::MemoryBlock bytes;
    uint64_t started = 0;
    bool read = false, malformed = false;
    std::atomic<Stage> stage{Stage::queued};
    std::atomic<bool> discarded{false};

    void discard() noexcept
    {
        discarded.store(true, std::memory_order_release);
        auto queued = Stage::queued;
        stage.compare_exchange_strong(queued, Stage::finished);
    }

    static void CALLBACK run(PTP_CALLBACK_INSTANCE, void* context) noexcept
    {
        const std::unique_ptr<std::shared_ptr<ActiveStatusRead>> owner(
            static_cast<std::shared_ptr<ActiveStatusRead>*>(context));
        auto& request = **owner;
        auto queued = Stage::queued;
        if (!request.stage.compare_exchange_strong(queued, Stage::reading)) return;
        try
        {
            juce::String error;
            request.started = GetTickCount64();
            if (!request.discarded.load(std::memory_order_acquire))
            {
                StatusReadLock lock(request.path);
                if (lock.locked && !request.discarded.load(std::memory_order_acquire))
                {
                    SystemRoute::readLockedStatusBytes(lock.file, error, request.bytes, request.previous.get());
                    request.read = error.isEmpty();
                    request.malformed = malformedStatus(lock.file, error);
                }
            }
            request.stage.store(Stage::released, std::memory_order_release);
            if (request.read && request.bytes.getSize() != 0 && !request.discarded.load(std::memory_order_acquire))
            {
                request.status = SystemRoute::decodeStatus(request.bytes, error);
                request.read = error.isEmpty();
                request.malformed = !request.read;
            }
        }
        catch (...)
        {
            request.read = request.malformed = false; // Retry under the existing watchdog.
        }
        request.stage.store(Stage::finished, std::memory_order_release);
    }
};
void RouteProcess::queueActiveStatusRead()
{
    try
    {
        auto request = std::make_shared<ActiveStatusRead>();
        request->path = statusFile;
        request->previous = admittedStatusBytes;
        auto* context = new std::shared_ptr<ActiveStatusRead>(request);
        if (TrySubmitThreadpoolCallback(ActiveStatusRead::run, context, nullptr))
            activeStatusRead = std::move(request);
        else
            delete context;
    }
    catch (const std::bad_alloc&) {} // Preserve state and retry on a later tick.
}
void RouteProcess::discardPendingStatusRead() noexcept
{
    if (activeStatusRead) activeStatusRead->discard();
}
RouteProcess::~RouteProcess()
{
    // No destructor wait/UI freeze. Never target a name/PID or another job.
    discardGraphEdit();
    discardPendingStatusRead();
    if (uiGuard) uiGuard->requestRelease();
    if (job && assigned) TerminateJobObject(job, 99);
    else if (process) TerminateProcess(process, 99); // Own never-resumed bootstrap child only.
    for (const auto& child : descendants) if (child.handle) CloseHandle(child.handle);
    if (streamAdmission) CloseHandle(streamAdmission);
    if (process) CloseHandle(process);
    if (job) CloseHandle(job); // Private KILL_ON_JOB_CLOSE fallback, not a success claim.
}
bool RouteProcess::fault(DWORD error, const char* reason)
{
    if (!info.winError)
    { info.winError = error ? error : ERROR_GEN_FAILURE; info.reason = reason; }
    return false;
}
void RouteProcess::cleanupFailure(DWORD error)
{
    if (!info.cleanupError) info.cleanupError = error ? error : ERROR_GEN_FAILURE;
    fault(info.cleanupError, "owned-cleanup-incomplete");
}
void RouteProcess::closeStreamAdmission()
{
    if (!streamAdmission) return;
    if (CloseHandle(streamAdmission)) streamAdmission = nullptr;
    else cleanupFailure(GetLastError());
}
bool RouteProcess::closeHandles()
{
    discardGraphEdit();
    closeStreamAdmission();
    if (uiGuard)
    {
        uiGuard->requestRelease();
        if (!consumeUiGuard()) return false;
    }
    auto close = [&](HANDLE& handle)
    {
        if (!handle) return;
        if (CloseHandle(handle)) handle = nullptr;
        else cleanupFailure(GetLastError());
    };
    for (auto& child : descendants) close(child.handle);
    descendants.erase(std::remove_if(descendants.begin(), descendants.end(),
        [](const RetainedProcess& p) { return !p.handle; }), descendants.end());
    close(process); close(job);
    return !process && !job && !streamAdmission && descendants.empty();
}
bool RouteProcess::cleanlyReleased() const noexcept
{
    if (process || job || streamAdmission || uiGuard || !descendants.empty() || !info.cleanupComplete || info.cleanupPending
        || info.cleanupError || info.winError || info.forced || info.cleanupDeadlineExpired
        || !info.jobSnapshotsComplete || !info.retainedProcessesExited || info.retainedIdentitiesTruncated) return false;
    return (info.phase == Phase::idle && info.processId == 0)
        || (info.phase == Phase::stopped && info.exitCodeValid && info.exitCode == 0);
}
bool RouteProcess::resourcesReleased() const noexcept
{
    return !process && !job && !streamAdmission && !uiGuard && descendants.empty() && info.cleanupComplete
        && !info.cleanupPending && !info.cleanupError && info.retainedProcessesExited;
}
bool RouteProcess::consumeUiGuard()
{
    if (!uiGuard) return true;
    auto result = uiGuard->takeResult();
    if (!result) return false;
    // Result belongs only to these retained objects, never to a later launch.
    if (result->rootPid != info.processId || result->ownerCreated != info.ownerCreated)
    { info.jobSnapshotsComplete = false; cleanupFailure(ERROR_INVALID_DATA); uiGuard.reset(); return true; }
    if (result->fired)
    {
        discardPendingStatusRead();
        info.forced = true; forceIssued = true; forceAt = result->firedAt;
        if (!stopRequested) { stopRequested = true; stopAt = result->firedAt; }
        info.phase = Phase::stopping;
        fault(ERROR_TIMEOUT, result->stopDeadline ? "authoring-stop-guard" : "authoring-ui-poll-watchdog");
    }
    if (!result->snapshotComplete)
    { info.jobSnapshotsComplete = false; cleanupFailure(result->snapshotError); }
    if (result->terminationError) cleanupFailure(result->terminationError);
    if (result->closeError) cleanupFailure(result->closeError);
    for (auto& child : result->descendants)
    {
        if (std::any_of(descendants.begin(), descendants.end(), [&](const RetainedProcess& p) { return p.id == child.id; }))
        {
            if (CloseHandle(child.handle)) child.handle = nullptr;
            else cleanupFailure(GetLastError());
            continue;
        }
        if (descendants.size() >= maximumProcesses)
        { info.jobSnapshotsComplete = false; cleanupFailure(ERROR_MORE_DATA); continue; }
        try { descendants.push_back({child.id, child.handle}); }
        catch (const std::bad_alloc&)
        { info.jobSnapshotsComplete = false; cleanupFailure(ERROR_NOT_ENOUGH_MEMORY); continue; }
        child.handle = nullptr;
        info.retainedDescendants = static_cast<DWORD>(descendants.size());
        if (info.retainedIdentityCount < info.retainedProcessIds.size())
            info.retainedProcessIds[info.retainedIdentityCount++] = child.id;
        else info.retainedIdentitiesTruncated = true;
    }
    // Worker closed its job/process duplicates before publishing this result.
    uiGuard.reset(); return true;
}
DWORD RouteProcess::queryJobMembership(HANDLE candidate, bool& member) const noexcept
{
    member = false; if (!job || !candidate) return ERROR_INVALID_HANDLE;
    BOOL belongs = FALSE;
    if (!IsProcessInJob(candidate, job, &belongs)) return GetLastError();
    member = belongs != FALSE; return ERROR_SUCCESS;
}
bool RouteProcess::retainJobProcesses()
{
    if (!job || !assigned) return true;
    constexpr size_t bytes = offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList) + maximumProcesses * sizeof(ULONG_PTR);
    std::array<ULONG_PTR, (bytes + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR)> storage{};
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(storage.data());
    auto incomplete = [&](DWORD error)
    { info.jobSnapshotsComplete = false; cleanupFailure(error); return false; };
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, static_cast<DWORD>(bytes), nullptr))
        return incomplete(GetLastError());
    if (list->NumberOfProcessIdsInList > maximumProcesses
        || list->NumberOfProcessIdsInList != list->NumberOfAssignedProcesses) return incomplete(ERROR_MORE_DATA);
    const auto budget = GetTickCount64() + 16;
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i)
    {
        if (GetTickCount64() >= budget) return incomplete(ERROR_TIMEOUT);
        const auto value = list->ProcessIdList[i];
        if (!value || value > MAXDWORD) return incomplete(ERROR_INVALID_DATA);
        const DWORD id = static_cast<DWORD>(value);
        if (id == info.processId || std::any_of(descendants.begin(), descendants.end(),
            [id](const RetainedProcess& p) { return p.id == id; })) continue;
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, id);
        if (!handle) return incomplete(GetLastError());
        bool member = false; const DWORD error = queryJobMembership(handle, member);
        if (error || !member || descendants.size() >= maximumProcesses)
        {
            if (!CloseHandle(handle)) cleanupFailure(GetLastError());
            return incomplete(error ? error : !member ? ERROR_INVALID_DATA : ERROR_MORE_DATA);
        }
        try { descendants.push_back({id, handle}); }
        catch (const std::bad_alloc&)
        { if (!CloseHandle(handle)) cleanupFailure(GetLastError()); return incomplete(ERROR_NOT_ENOUGH_MEMORY); }
        info.retainedDescendants = static_cast<DWORD>(descendants.size());
        if (info.retainedIdentityCount < info.retainedProcessIds.size())
            info.retainedProcessIds[info.retainedIdentityCount++] = id;
        else info.retainedIdentitiesTruncated = true;
    }
    // These snapshots qualify only retained HANDLEs; ephemeral creation/exit
    // between snapshots is not a complete process-history/sandbox guarantee.
    return true;
}
bool RouteProcess::barrierComplete()
{
    bool signaled = true;
    auto observe = [&](HANDLE handle)
    {
        if (!handle) return;
        const DWORD wait = WaitForSingleObject(handle, 0);
        if (wait == WAIT_FAILED) cleanupFailure(GetLastError());
        if (wait != WAIT_OBJECT_0) signaled = false;
    };
    observe(process); for (const auto& child : descendants) observe(child.handle);
    info.retainedProcessesExited = signaled;
    if (!signaled || !info.jobSnapshotsComplete) return false;
    if (!job || !assigned) return true;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr))
    { cleanupFailure(GetLastError()); return false; }
    return accounting.ActiveProcesses == 0;
}
void RouteProcess::beginStop(uint64_t now)
{
    if (!stopRequested)
    {
        discardPendingStatusRead();
        discardGraphEdit();
        stopRequested = true; stopAt = now;
        // Keep an unopened admission event available for a just-resumed child
        // to reach its cooperative stop path. stopRequested prevents any grant.
        if (uiGuard) uiGuard->armStop(stopAt, stopGrace);
        else retainJobProcesses();
        // With a live guard, only its claimed expiry or force() after disarm
        // may enumerate immediately before termination. Never race background
        // enumeration/kill merely because requestStop arrived at that instant.
    }
    if (info.phase != Phase::faulted) info.phase = Phase::stopping;
}
void RouteProcess::force(uint64_t now)
{
    if (forceIssued || !process) { forcePending = false; return; }
    forcePending = true;
    if (uiGuard)
    {
        // Never race background enumeration/termination with the UI force path.
        uiGuard->requestRelease();
        if (!consumeUiGuard()) return;
        if (forceIssued) { forcePending = false; return; }
    }
    forcePending = false;
    retainJobProcesses(); forceIssued = true; forceAt = now;
    info.forced = true; info.phase = Phase::stopping;
    fault(ERROR_TIMEOUT, kind == Kind::authoring ? "owned-authoring-forced-stop" : "owned-route-forced-stop");
    const BOOL terminated = assigned ? TerminateJobObject(job, 99) : TerminateProcess(process, 99);
    if (!terminated) cleanupFailure(GetLastError());
    closeStreamAdmission();
}
bool RouteProcess::launch(const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                          DWORD startupMs, DWORD stopGraceMs, bool recordTransportTiming)
{ return launchImpl(Kind::systemRoute, exe, config, freshStatus, startupMs, stopGraceMs, false, recordTransportTiming); }
bool RouteProcess::launchPrepared(const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                                  DWORD startupMs, DWORD stopGraceMs)
{ return launchImpl(Kind::systemRoute, exe, config, freshStatus, startupMs, stopGraceMs, false, false, true); }
bool RouteProcess::launchAuthoring(const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                                   DWORD startupMs, DWORD stopGraceMs, bool embeddedUiGuard)
{ return launchImpl(Kind::authoring, exe, config, freshStatus, startupMs, stopGraceMs, embeddedUiGuard); }
bool RouteProcess::launchImpl(Kind nextKind, const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                              DWORD startupMs, DWORD stopGraceMs, bool embeddedUiGuard, bool recordTransportTiming, bool deferStreams)
{
    if (process || job || streamAdmission || uiGuard || !descendants.empty() || !info.cleanupComplete) return false;
    discardPendingStatusRead();
    discardGraphEdit();
    info = {}; issuedGraph = issuedSharedMode = issuedSilentPrefill = 0; revisionContent.clear(); admittedStatusBytes.reset(); activeStatusRead.reset();
    assigned = stopRequested = forceIssued = forcePending = sawTerminalStatus = streamAdmissionGranted = false;
    kind = nextKind;
    if (!exe.existsAsFile() || !config.existsAsFile() || config.getSize() <= 0 || config.getSize() >= statusLimit
        || freshStatus.exists() || !freshStatus.getParentDirectory().isDirectory() || freshStatus == config || freshStatus == exe
        || !juce::File::isAbsolutePath(exe.getFullPathName()) || !juce::File::isAbsolutePath(config.getFullPathName())
        || !juce::File::isAbsolutePath(freshStatus.getFullPathName()) || startupMs == 0 || startupMs > 120000 || stopGraceMs > 10000)
    { fault(ERROR_INVALID_PARAMETER, "launch-contract"); info.phase = Phase::faulted; return false; }
    executable = exe; statusFile = freshStatus; startupLimit = startupMs; stopGrace = stopGraceMs;
    const auto gateName = deferStreams ? transport::WorkerProcess::uniqueLocalName(L"AuraCutover") : std::wstring{};
    if (deferStreams && gateName.empty())
    { fault(ERROR_GEN_FAILURE, "stream-admission-name"); info.phase = Phase::faulted; return false; }
    job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    { const DWORD error = GetLastError(); fault(error, "owned-job-create"); info.cleanupComplete = closeHandles() && !info.cleanupError; info.phase = Phase::faulted; return false; }
    auto command = quote(exe.getFullPathName()) + (kind == Kind::authoring ? L" --session-authoring " : L" --system-route ")
        + quote(config.getFullPathName()) + L" " + quote(freshStatus.getFullPathName());
    if (kind == Kind::systemRoute && recordTransportTiming) command += L" --record-transport-timing";
    if (deferStreams) command += L" --defer-streams " + quote(juce::String(gateName.c_str()));
    if (command.size() >= 32767)
    { fault(ERROR_INVALID_PARAMETER, "launch-command"); info.cleanupComplete = closeHandles() && !info.cleanupError; info.phase = Phase::faulted; return false; }
    if (deferStreams)
    {
        SetLastError(ERROR_SUCCESS);
        streamAdmission = CreateEventW(nullptr, TRUE, FALSE, gateName.c_str());
        const DWORD error = GetLastError();
        if (!streamAdmission || error == ERROR_ALREADY_EXISTS)
        {
            fault(error, "stream-admission-create");
            info.cleanupComplete = closeHandles() && !info.cleanupError;
            info.phase = Phase::faulted;
            return false;
        }
    }
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe.getFullPathName().toWideCharPointer(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &child))
    { const DWORD error = GetLastError(); fault(error, "owned-process-create"); info.cleanupComplete = closeHandles() && !info.cleanupError; info.phase = Phase::faulted; return false; }
    process = child.hProcess; info.processId = child.dwProcessId; info.cleanupComplete = false;
    info.cleanupPending = true; info.retainedProcessesExited = false;
    info.ownerCreated = created(process);
    DWORD error = info.ownerCreated ? ERROR_SUCCESS : GetLastError();
    assigned = AssignProcessToJobObject(job, process) != FALSE;
    if (!assigned && !error) error = GetLastError();
    if (!error && assigned && kind == Kind::authoring && embeddedUiGuard)
    {
        try { uiGuard = std::make_unique<AuthoringUiGuard>(); }
        catch (const std::bad_alloc&) { error = ERROR_NOT_ENOUGH_MEMORY; }
        if (!error && !uiGuard->start(job, process, info.processId, info.ownerCreated, startupLimit, error)) uiGuard.reset();
        if (error) fault(error, "authoring-ui-guard-bootstrap");
    }
    const bool resumed = !error && assigned && ResumeThread(child.hThread) != static_cast<DWORD>(-1);
    if (!resumed && !error) error = GetLastError();
    if (!CloseHandle(child.hThread)) cleanupFailure(GetLastError());
    launchedAt = lastAdvancedAt = GetTickCount64();
    if (!resumed)
    { fault(error, "owned-process-bootstrap"); beginStop(launchedAt); force(launchedAt); return false; }
    info.phase = Phase::starting; return true;
}
bool RouteProcess::preparedStreamsReady() const noexcept
{
    const auto& status = info.routeStatus;
    return streamAdmission && !streamAdmissionGranted && !stopRequested && !info.winError
        && info.phase == Phase::active && info.ownerCreated && info.statusRevision && status["awaitingStreamAdmission"].isBool()
        && bool(status["awaitingStreamAdmission"]) && preparedStatus(status) && process
        && GetTickCount64() - lastAdvancedAt < startupLimit && created(process) == info.ownerCreated
        && WaitForSingleObject(streamAdmission, 0) == WAIT_TIMEOUT && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}
bool RouteProcess::releasePreparedStreams()
{
    if (!preparedStreamsReady()) return false;
    if (!SetEvent(streamAdmission))
    {
        fault(GetLastError(), "stream-admission-signal");
        closeStreamAdmission();
        beginStop(GetTickCount64());
        return false;
    }
    streamAdmissionGranted = true;
    closeStreamAdmission();
    if (info.cleanupError) beginStop(GetTickCount64());
    return true;
}
bool RouteProcess::adoptPrepared(RouteProcess& successor)
{
    if (this == &successor || !cleanlyReleased() || !successor.releasePreparedStreams()) return false;

    // The previous job is empty. Transfer the successor's job, status identity
    // and polling state together so it stays covered by the ordinary owner.
    const auto state = [](RouteProcess& r)
    {
        return std::tie(r.executable, r.statusFile, r.process, r.job, r.streamAdmission, r.uiGuard,
            r.descendants, r.info, r.revisionContent, r.admittedStatusBytes, r.activeStatusRead, r.graphWrite,
            r.launchedAt, r.lastAdvancedAt, r.stopAt, r.forceAt, r.issuedGraph, r.issuedSharedMode, r.issuedSilentPrefill,
            r.startupLimit, r.stopGrace, r.kind, r.assigned, r.stopRequested, r.forceIssued,
            r.forcePending, r.sawTerminalStatus, r.streamAdmissionGranted);
    };
    auto oldState = state(*this);
    auto newState = state(successor);
    oldState.swap(newState);
    return true;
}
void RouteProcess::requestStop()
{
    if (!process && !job) return;
    beginStop(GetTickCount64());
}
struct RouteProcess::GraphWrite
{
    juce::File target, pending;
    juce::var graph;
    DWORD pid = 0, error = ERROR_SUCCESS;
    uint64_t created = 0, sequence = 0;
    bool prepareFirstEditor = false;
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::atomic<bool> done{false}, discarded{false};

    std::shared_ptr<std::atomic<unsigned>> writers;

    ~GraphWrite()
    {
        if (handle == INVALID_HANDLE_VALUE) return;
        // Only this CREATE_NEW reservation can still be open here. Abandon
        // complete, superseded snapshots by handle. Never delete by path or
        // remove a published request, a previous session or a failed write.
        if (!error)
        {
            FILE_DISPOSITION_INFO disposition{TRUE};
            SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
        }
        CloseHandle(handle);
    }

    // No process or UI pointer escapes the owner. A slow drive can finish a
    // private .pending file after Stop, but the writer cannot rename it.
    static void CALLBACK run(PTP_CALLBACK_INSTANCE, void* context) noexcept
    {
        auto* input = static_cast<std::shared_ptr<GraphWrite>*>(context);
        // Drop the callback's JUCE objects and any canceled file reservation
        // before allowing the application to tear down JUCE.
        struct Finished
        {
            std::shared_ptr<std::atomic<unsigned>> writers;
            ~Finished() { writers->fetch_sub(1, std::memory_order_release); }
        } finished{(*input)->writers};
        const std::unique_ptr<std::shared_ptr<GraphWrite>> owner(input);
        auto& request = **owner;
        try
        {
            if (!request.discarded.load(std::memory_order_acquire))
            {
                juce::String bytes;
                request.error = encodeGraphRequest(request.graph, request.sequence, request.pid, request.created,
                                                   request.prepareFirstEditor, bytes);
                // Retain readGraphFile's depth, completeness and shape checks
                // without writing a second copy of the entire rack to disk.
                if (!request.error && !request.discarded.load(std::memory_order_acquire))
                {
                    juce::var validated;
                    const auto size = bytes.getNumBytesAsUTF8();
                    if (!detail::completeLiveReceiptJson(bytes.toRawUTF8(), size)
                        || juce::JSON::parse(bytes, validated).failed() || !graphSessionShape(validated)
                        || !graphRequestIdentity(validated, request.sequence, request.pid, request.created))
                        request.error = ERROR_INVALID_DATA;
                    else if (!request.discarded.load(std::memory_order_acquire))
                        request.error = writePendingRouteFile(request.pending, bytes, request.handle, true);
                }
            }
            request.graph = juce::var{};
        }
        catch (...) { request.error = ERROR_NOT_ENOUGH_MEMORY; }
        request.done.store(true, std::memory_order_release);
    }
};

bool RouteProcess::nextGraphSequence(uint64_t& sequence, juce::String& error) const
{
    error.clear(); sequence = 0;
    uint64_t received = 0, receivedMode = 0;
    graphSequence(info.routeStatus["sharedModeSequence"], receivedMode);
    if (graphWrite || kind != Kind::systemRoute || stopRequested || info.phase != Phase::active || !process
        || WaitForSingleObject(process, 0) != WAIT_TIMEOUT || created(process) != info.ownerCreated
        || info.routeStatus["phase"].toString() != "running"
        || !info.routeStatus["graphHandoffCapability"].isString()
        || info.routeStatus["graphHandoffCapability"].toString() != graphHandoffCapability
        || !graphSequence(info.routeStatus["graphSequence"], received) || issuedGraph > received
        || !graphIdle(info.routeStatus) || received == UINT64_MAX || issuedSharedMode > receivedMode
        || int(info.routeStatus["sharedModeResult"]) == E_PENDING)
    { error = "The current route cannot accept a graph request."; return false; }
    sequence = received + 1;
    return true;
}

void RouteProcess::discardGraphEdit() noexcept
{
    if (graphWrite) graphWrite->discarded.store(true, std::memory_order_release);
    graphWrite.reset();
}

bool RouteProcess::queueGraphEdit(const juce::var& graph, uint64_t& sequence, juce::String& error, bool prepareFirstEditor)
{
    if (!nextGraphSequence(sequence, error)) return false;
    if (!graphSessionShape(graph))
    { error = "Invalid rack edit."; sequence = 0; return false; }
    try
    {
        auto request = std::make_shared<GraphWrite>();
        request->pid = info.processId; request->created = info.ownerCreated;
        request->sequence = sequence; request->prepareFirstEditor = prepareFirstEditor;
        request->target = graphRequestFile(statusFile.getParentDirectory(), sequence);
        request->pending = pendingRouteFile(request->target);
        // Undo may retain individual slots. Do not share mutable JUCE arrays
        // or DynamicObjects between the worker thread and the control desk.
        request->graph = graph.clone();
        if (!graphWriters) graphWriters = std::make_shared<std::atomic<unsigned>>(0);
        request->writers = graphWriters;
        auto* context = new std::shared_ptr<GraphWrite>(request);
        graphWriters->fetch_add(1, std::memory_order_relaxed);
        if (TrySubmitThreadpoolCallback(GraphWrite::run, context, nullptr))
        {
            graphWrite = std::move(request);
            return true;
        }
        delete context;
        graphWriters->fetch_sub(1, std::memory_order_release);
    }
    catch (const std::bad_alloc&) {}
    sequence = 0; error = "Cannot schedule the rack edit."; return false;
}

RouteProcess::EditPublication RouteProcess::publishGraphEdit(uint64_t sequence, juce::String& error)
{
    error.clear();
    if (!graphWrite || !sequence || sequence != graphWrite->sequence)
    { error = "No matching rack edit."; return EditPublication::refused; }
    if (!graphWrite->done.load(std::memory_order_acquire)) return EditPublication::waiting;
    const auto request = std::move(graphWrite);
    uint64_t expected = 0;
    if (request->pid != info.processId || request->created != info.ownerCreated
        || !nextGraphSequence(expected, error) || expected != sequence
        || GetTickCount64() - lastAdvancedAt >= startupLimit
        || request->target != graphRequestFile(statusFile.getParentDirectory(), sequence))
    {
        error = "The route changed before the rack edit was ready.";
        return EditPublication::refused;
    }
    const auto result = finishPendingRouteFile(request->handle, request->error, request->pending, request->target);
    if (result)
    {
        if (request->target.exists()) issuedGraph = sequence;
        error = "Cannot stage graph request: " + juce::String(result);
        return EditPublication::refused;
    }
    issuedGraph = sequence;
    return EditPublication::published;
}

bool RouteProcess::requestGraph(const juce::File& source, uint64_t& sequence, juce::String& error, bool prepareFirstEditor)
{
    if (!nextGraphSequence(sequence, error)) return false;
    const auto staged = stageGraphRequest(source, statusFile.getParentDirectory(), sequence, info.processId, info.ownerCreated,
                                          prepareFirstEditor);
    // If CREATE_NEW succeeded but write failed, the sequence may be rejected by
    // the router. Refuse another request until that receipt arrives.
    if (graphRequestFile(statusFile.getParentDirectory(), sequence).exists()) issuedGraph = sequence;
    if (staged) { error = "Cannot stage graph request: " + juce::String(staged); return false; }
    issuedGraph = sequence; return true;
}
bool RouteProcess::requestSharedOutputMode(uint64_t sequence, bool raw)
{
    if (graphWrite || kind != Kind::systemRoute || stopRequested || info.phase != Phase::active || !process
        || WaitForSingleObject(process, 0) != WAIT_TIMEOUT || created(process) != info.ownerCreated
        || GetTickCount64() - lastAdvancedAt >= startupLimit) return false;

    const auto& status = info.routeStatus;
    uint64_t received = 0, receivedGraph = 0;
    const auto mode = status["outputMode"].toString();
    const auto output = status["outputId"].toString();
    if (status["phase"].toString() != "running" || status["outputBackend"].toString() != "wasapi"
        || (mode != "shared" && mode != "shared-raw") || raw == (mode == "shared-raw")
        || !status["outputId"].isString() || output.isEmpty()
        || !status["sharedModeReady"].isBool() || !bool(status["sharedModeReady"])
        || !integer(status["sharedModeResult"], INT32_MIN, 0) || int(status["sharedModeResult"]) == E_PENDING
        || !graphSequence(status["sharedModeSequence"], received) || received == UINT64_MAX || sequence != received + 1
        || issuedSharedMode > received || !graphSequence(status["graphSequence"], receivedGraph) || issuedGraph > receivedGraph
        || !graphIdle(status) || !status["graphCleanupComplete"].isBool() || !bool(status["graphCleanupComplete"])) return false;

    const auto request = sharedModeRequestFile(statusFile.getParentDirectory(), info.processId, info.ownerCreated, sequence);
    const auto error = stageSharedModeRequest(request, info.processId, info.ownerCreated, sequence, receivedGraph, output,
        mode == "shared-raw", raw);
    if (!error || request.exists()) issuedSharedMode = sequence;
    return error == ERROR_SUCCESS;
}
bool RouteProcess::requestSilentPrefill(uint64_t sequence, int frames)
{
    if (graphWrite || kind != Kind::systemRoute || stopRequested || info.phase != Phase::active || !process
        || WaitForSingleObject(process, 0) != WAIT_TIMEOUT || created(process) != info.ownerCreated
        || GetTickCount64() - lastAdvancedAt >= startupLimit) return false;
    const auto& status = info.routeStatus;
    uint64_t received = 0, graph = 0;
    const auto current = status["prefillFrames"];
    const auto output = status["outputId"].toString();
    if (status["phase"] != juce::var("running") || status["silentPrefillAvailable"] != juce::var(true)
        || !graphSequence(status["silentPrefillSequence"], received) || received == UINT64_MAX || sequence != received + 1
        || issuedSilentPrefill > received || !graphSequence(status["graphSequence"], graph) || issuedGraph > graph
        || !graphIdle(status) || output.isEmpty() || !current.isInt() || frames == int(current)
        || frames < 512 || frames % int(transport::frames) || frames > int(status["startupPrefillFrames"])) return false;
    const auto file = silentPrefillRequestFile(statusFile.getParentDirectory(), info.processId, info.ownerCreated, sequence);
    const auto error = stageSilentPrefillRequest(file, info.processId, info.ownerCreated, sequence, graph, output, int(current), frames);
    if (!error || file.existsAsFile()) issuedSilentPrefill = sequence;
    return error == ERROR_SUCCESS;
}
bool RouteProcess::cancelSilentPrefill(uint64_t sequence)
{
    if (!sequence || sequence != issuedSilentPrefill || kind != Kind::systemRoute || stopRequested || info.phase != Phase::active
        || !process || WaitForSingleObject(process, 0) != WAIT_TIMEOUT || created(process) != info.ownerCreated) return false;
    const auto& status = info.routeStatus;
    uint64_t received = 0, graph = 0;
    if (!graphSequence(status["silentPrefillSequence"], received) || !graphSequence(status["graphSequence"], graph)
        || received > sequence || (received == sequence && int(status["silentPrefillResult"]) != E_PENDING)) return false;
    const auto file = silentPrefillRequestFile(statusFile.getParentDirectory(), info.processId, info.ownerCreated, sequence, true);
    return file.existsAsFile() || !stageSilentPrefillRequest(file, info.processId, info.ownerCreated, sequence, graph,
        status["outputId"].toString(), int(status["prefillFrames"]), 0);
}
bool RouteProcess::validateStatus(const juce::var& root, uint64_t now, bool& advanced)
{
    advanced = false;
    const juce::StringArray phases{"idle", "validating", "worker-starting", "audio-starting", "priming", "running", "draining", "stopping", "stopped", "faulted"};
    const juce::StringArray authoringPhases{"loading", "editing", "saving", "stopped", "faulted"};
    const auto name = root["phase"].toString(); const bool terminalPhase = name == "stopped" || name == "faulted";
    if (!root.isObject() || !root["schema"].isString()
        || root["schema"].toString() != (kind == Kind::authoring ? "aura-session-authoring-v1" : "aura-system-route-v1")
        || !integer(root["ownerPid"], 1, MAXDWORD) || static_cast<juce::int64>(root["ownerPid"]) != info.processId
        || !root["ownerCreated"].isString() || root["ownerCreated"].toString() != juce::String(info.ownerCreated)
        || created(process) != info.ownerCreated || !integer(root["revision"], 1, INT64_MAX)
        || !root["phase"].isString() || !(kind == Kind::authoring ? authoringPhases : phases).contains(name) || !root["terminal"].isBool()
        || static_cast<bool>(root["terminal"]) != terminalPhase || !integer(root["error"], INT32_MIN, INT32_MAX)
        || !root["reason"].isString() || !root["stopEvent"].isString())
        return fault(ERROR_INVALID_DATA, "status-identity-or-contract");
    if (kind == Kind::systemRoute && root.hasProperty("awaitingStreamAdmission")
        && (!root["awaitingStreamAdmission"].isBool() || (bool(root["awaitingStreamAdmission"]) && !preparedStatus(root))))
        return fault(ERROR_INVALID_DATA, "stream-admission-status-contract");
    if (streamAdmission && !streamAdmissionGranted && (name == "audio-starting" || name == "priming" || name == "running"))
        return fault(ERROR_INVALID_DATA, "stream-admission-not-granted");
    if (kind == Kind::authoring)
    {
        const auto event = root["stopEvent"].toString();
        const auto prefix = "Local\\AuraAuthoringStop-" + juce::String(info.processId) + "-";
        const auto suffix = event.substring(prefix.length());
        // Allow the loading window before its cooperative event is available.
        // A nonempty event must be this root's fresh UUID namespace, never a
        // system-route event or registry-resolvable ProgID.
        bool syntax = event.startsWith(prefix) && suffix.length() == 38 && suffix[0] == '{' && suffix[37] == '}'
            && suffix != "{00000000-0000-0000-0000-000000000000}";
        for (int i = 1; i < 37 && syntax; ++i)
        {
            const auto c = suffix[i];
            if (i == 9 || i == 14 || i == 19 || i == 24) syntax = c == '-';
            else syntax = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        }
        if ((!event.isEmpty() && !syntax) || (event.isEmpty() && name != "loading")
            || !root["sessionSnapshotSaved"].isBool()
            || (bool(root["sessionSnapshotSaved"]) && (name != "stopped" || static_cast<juce::int64>(root["error"]) != 0)))
            return fault(ERROR_INVALID_DATA, "authoring-status-contract");
    }
    if (kind == Kind::systemRoute && (root.hasProperty("sharedModeReady") || root.hasProperty("sharedModeSequence")
        || root.hasProperty("sharedModeResult") || root.hasProperty("sharedModeBufferFrames")))
    {
        uint64_t sequence = 0;
        if (!root["sharedModeReady"].isBool() || !graphSequence(root["sharedModeSequence"], sequence)
            || !integer(root["sharedModeResult"], INT32_MIN, 0) || !integer(root["sharedModeBufferFrames"], 0, INT32_MAX)
            || (int(root["sharedModeResult"]) == E_PENDING && (!sequence || bool(root["sharedModeReady"])))
            || (bool(root["sharedModeReady"]) && (name != "running" || root["outputBackend"].toString() != "wasapi"
                || (root["outputMode"].toString() != "shared" && root["outputMode"].toString() != "shared-raw"))))
            return fault(ERROR_INVALID_DATA, "shared-mode-status-contract");
    }
    if (kind == Kind::systemRoute && root.hasProperty("sessionSnapshotRecoverable"))
    {
        const bool recovery = bool(root["sessionSnapshotRecoverable"]);
        if (!root["sessionSnapshotRecoverable"].isBool() || (recovery &&
            (name != "faulted" || static_cast<juce::int64>(root["error"]) >= 0
             || (root["reason"].toString() != "capture-fault" && root["reason"].toString() != "render-fault")
             || !root["sessionSnapshotSaved"].isBool() || bool(root["sessionSnapshotSaved"])
             || !root["backendStopCompleted"].isBool() || !bool(root["backendStopCompleted"])
             || !root["workerCleanupComplete"].isBool() || !bool(root["workerCleanupComplete"])
             || !root["workerForced"].isBool() || bool(root["workerForced"])
             || !integer(root["workerCleanupError"], 0, 0)
             || !root["workerExitCodeValid"].isBool() || !bool(root["workerExitCodeValid"])
             || !integer(root["workerExitCode"], 0, 0))))
            return fault(ERROR_INVALID_DATA, "recovery-status-contract");
    }
    if (kind == Kind::systemRoute && root.hasProperty("sessionSnapshotReprepare"))
    {
        if (!root["sessionSnapshotReprepare"].isBool() || (bool(root["sessionSnapshotReprepare"]) &&
            (name != "faulted" || static_cast<juce::int64>(root["error"]) != HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED)
             || !root["sessionSnapshotSaved"].isBool() || bool(root["sessionSnapshotSaved"])
             || !root["sessionSnapshotRecoverable"].isBool() || bool(root["sessionSnapshotRecoverable"])
             || !root["backendStopCompleted"].isBool() || !bool(root["backendStopCompleted"])
             || !root["workerCleanupComplete"].isBool() || !bool(root["workerCleanupComplete"])
             || !root["workerForced"].isBool() || bool(root["workerForced"])
             || !integer(root["workerCleanupError"], 0, 0)
             || !root["workerJobSnapshotsComplete"].isBool() || !bool(root["workerJobSnapshotsComplete"])
             || !root["workerRetainedProcessesExited"].isBool() || !bool(root["workerRetainedProcessesExited"])
             || !integer(root["workerError"], ERROR_PROCESS_ABORTED, ERROR_PROCESS_ABORTED)
             || !root["workerExitCodeValid"].isBool() || !bool(root["workerExitCodeValid"])
             || !integer(root["workerExitCode"], 9, 9)
             || root["workerInitializationError"].toString() != "Plugin latency or configuration changed; stopped preparation is required.")))
            return fault(ERROR_INVALID_DATA, "reprepare-status-contract");
    }
    const auto revision = static_cast<uint64_t>(static_cast<juce::int64>(root["revision"]));
    if (revision < info.statusRevision) return true; // Stale read never replaces accepted state or refreshes watchdog.
    const auto content = juce::JSON::toString(root, true);
    if (revision == info.statusRevision)
    {
        if (content != revisionContent) return fault(ERROR_INVALID_DATA, "status-revision-mutated");
        return true;
    }
    if (sawTerminalStatus && !terminalPhase) return fault(ERROR_INVALID_DATA, "status-after-terminal");
    if (kind == Kind::authoring && !info.routeStatus.isVoid() && info.routeStatus["stopEvent"].toString().isNotEmpty()
        && info.routeStatus["stopEvent"].toString() != root["stopEvent"].toString())
        return fault(ERROR_INVALID_DATA, "authoring-stop-event-mutated");
    info.statusRevision = revision; info.routeStatus = root; revisionContent = content;
    lastAdvancedAt = now; advanced = true;
    if (terminalPhase)
    {
        sawTerminalStatus = true;
        if (name == "faulted" || static_cast<juce::int64>(root["error"]) != 0)
            fault(ERROR_PROCESS_ABORTED, kind == Kind::authoring ? "authoring-reported-fault" : "route-reported-fault");
    }
    return true;
}
RouteProcess::Snapshot RouteProcess::poll(StatusPolling statusPolling)
{
    if (!process && !job) return info;
    const auto now = GetTickCount64();
    if (uiGuard) { uiGuard->touch(now); consumeUiGuard(); }
    const DWORD wait = process ? WaitForSingleObject(process, 0) : WAIT_OBJECT_0;
    if (wait == WAIT_FAILED) { cleanupFailure(GetLastError()); beginStop(now); force(now); }
    auto captureExit = [&]
    {
        if (!process) return true;
        DWORD code = 0;
        info.exitCodeValid = GetExitCodeProcess(process, &code) != FALSE;
        if (!info.exitCodeValid) { cleanupFailure(GetLastError()); return false; }
        info.exitCode = code;
        if (code != 0) fault(ERROR_PROCESS_ABORTED, kind == Kind::authoring ? "authoring-process-exit" : "route-process-exit");
        return true;
    };
    if (wait == WAIT_OBJECT_0 && process) captureExit();
    bool accepted = false, advanced = false;
    const auto admitStatus = [&](const juce::var& status, juce::MemoryBlock& bytes, uint64_t observedAt)
    {
        const bool repeated = status.isVoid();
        if (repeated)
        {
            accepted = created(process) == info.ownerCreated;
            if (!accepted) fault(ERROR_INVALID_DATA, "status-identity-or-contract");
        }
        else accepted = validateStatus(status, observedAt, advanced);
        if (!accepted) { beginStop(now); force(now); }
        const bool current = accepted && !repeated
            && static_cast<juce::int64>(status["revision"]) == static_cast<juce::int64>(info.statusRevision);
        if (current)
        {
            try { admittedStatusBytes = std::make_shared<juce::MemoryBlock>(std::move(bytes)); }
            catch (const std::bad_alloc&) { admittedStatusBytes.reset(); }
        }
        return current;
    };
    const auto rejectMalformed = [&]
    {
        fault(ERROR_INVALID_DATA, "status-malformed"); beginStop(now); force(now);
    };
    const auto readingStatusFile = [&]
    {
        return activeStatusRead && activeStatusRead->stage.load(std::memory_order_acquire) == ActiveStatusRead::Stage::reading;
    };
    const bool liveRead = info.phase == Phase::active && !stopRequested && wait == WAIT_TIMEOUT;
    const bool backgroundRead = liveRead && statusPolling == StatusPolling::backgroundWhileActive
        && info.routeStatus["phase"].toString() == "running";
    if (backgroundRead)
    {
        // At most one read per owner. Results are data only; the control thread
        // still validates the retained process and decides all lifecycle actions.
        if (activeStatusRead && activeStatusRead->stage.load(std::memory_order_acquire) == ActiveStatusRead::Stage::finished)
        {
            auto request = std::move(activeStatusRead);
            const auto sampledAt = std::min(now, request->started);
            if (!request->discarded.load(std::memory_order_acquire) && now - sampledAt < startupLimit)
            {
                if (request->read) admitStatus(request->status, request->bytes, sampledAt);
                else if (request->malformed) rejectMalformed();
            }
        }
    }
    else
    {
        discardPendingStatusRead();
        // A cooperative stop may ask the child to publish its terminal
        // record immediately. Let our in-flight shared read release first.
        const bool stopReadInFlight = !liveRead && readingStatusFile();
        if (!stopReadInFlight)
        {
            StatusReadLock lock(statusFile);
            if (lock.locked)
            {
                // Keep the lock through validation and the stop signal's
                // second read. Only the current owned status can authorize it.
                juce::String error; juce::MemoryBlock bytes;
                const auto status = SystemRoute::readLockedStatus(lock.file, error, &bytes, liveRead ? admittedStatusBytes.get() : nullptr);
                if (error.isEmpty())
                {
                    const bool current = admitStatus(status, bytes, now);
                    if (current && stopRequested && !info.stopSignalSent && !static_cast<bool>(status["terminal"]) && wait == WAIT_TIMEOUT && !forceIssued)
                    {
                        juce::String signalError;
                        info.stopSignalSent = kind == Kind::authoring ? AuthoringStatus::signalStop(statusFile, executable, signalError)
                            : SystemRoute::signalStop(statusFile, executable, signalError);
                        info.stopSignalError = signalError;
                    }
                }
                else if (malformedStatus(lock.file, error)) rejectMalformed();
            }
        }
    }
    if (sawTerminalStatus || wait == WAIT_OBJECT_0) beginStop(now);
    if (!stopRequested && wait == WAIT_TIMEOUT)
    {
        if (info.phase == Phase::starting && now - launchedAt >= startupLimit)
        { fault(ERROR_TIMEOUT, kind == Kind::authoring ? "authoring-startup-timeout" : "route-startup-timeout"); beginStop(now); force(now); }
        else if (info.phase == Phase::active && now - lastAdvancedAt >= startupLimit)
        { fault(ERROR_TIMEOUT, kind == Kind::authoring ? "authoring-status-watchdog" : "route-status-watchdog"); beginStop(now); force(now); }
        else if (accepted && advanced && (kind == Kind::authoring ? info.routeStatus["phase"].toString() != "loading"
            : info.routeStatus["phase"].toString() != "idle" && info.routeStatus["phase"].toString() != "validating"))
            info.phase = Phase::active;
    }
    if (stopRequested)
    {
        if (!sawTerminalStatus && wait == WAIT_OBJECT_0 && info.exitCodeValid && info.exitCode == 0
            && !info.winError && now - stopAt >= stopGrace)
            fault(ERROR_BROKEN_PIPE, kind == Kind::authoring ? "authoring-exited-without-terminal-status" : "route-exited-without-terminal-status");
        const bool outcomeKnown = sawTerminalStatus || info.winError || (info.exitCodeValid && info.exitCode != 0);
        // The initial wait can observe a live root that exits during status
        // I/O. The later HANDLE barrier is authoritative: capture its exact
        // terminal result again before closing it, including exit code 259.
        if (outcomeKnown && !readingStatusFile() && barrierComplete() && captureExit())
        {
            if (uiGuard)
            {
                uiGuard->requestRelease();
                if (!consumeUiGuard()) return info; // Two-phase, no UI-thread join.
                if (!barrierComplete()) return info;
            }
            const bool closed = closeHandles();
            info.cleanupComplete = closed && !info.cleanupError;
            info.cleanupPending = !closed && !info.cleanupDeadlineExpired;
            info.phase = info.winError || !info.cleanupComplete ? Phase::faulted : Phase::stopped;
            return info;
        }
        if (!forceIssued && (forcePending || now - stopAt >= stopGrace)) force(now);
        if (forceIssued && now - forceAt >= 1000)
        { cleanupFailure(ERROR_TIMEOUT); info.cleanupPending = false; info.cleanupDeadlineExpired = true; info.phase = Phase::faulted; }
    }
    if (backgroundRead && !activeStatusRead && !stopRequested)
        queueActiveStatusRead();
    return info;
}
}
