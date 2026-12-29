#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "LoopbackProbeProcess.h"
#include <string>

#if JUCE_WINDOWS
#include <windows.h>
#endif

namespace aura
{
namespace
{
constexpr uint32_t cancelledExit = 2;
#if JUCE_WINDOWS
constexpr uint64_t deadlineMs = 20000, stopGraceMs = 2500;
constexpr DWORD forcedExit = 99;

DWORD nativeError() noexcept
{
    const auto error = GetLastError();
    return error ? error : ERROR_GEN_FAILURE;
}
bool validArguments(const juce::StringArray& args)
{
    if (args.size() < 3 || args.size() > 22
        || (args[0] != "--inspect" && args[0] != "--measure")
        || !juce::File::isAbsolutePath(args[2])) return false;
    for (const auto& arg : args)
    {
        if (arg.isEmpty() || arg.length() > 4096
            || arg == "--cancel-event" || arg == "--digital-loopback") return false;
        for (const auto c : arg) if (c < 32 || c == 127) return false;
    }
    return true;
}
std::wstring quote(const juce::String& argument)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (const wchar_t c : std::wstring(argument.toWideCharPointer()))
    {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        result += c;
        slashes = 0;
    }
    result.append(slashes * 2, L'\\');
    result += L'"';
    return result;
}
#endif
}

struct LoopbackProbeProcess::State
{
    Snapshot snapshot;
#if JUCE_WINDOWS
    HANDLE process = nullptr, job = nullptr, stop = nullptr;
    bool assigned = false, stopRequested = false, forceIssued = false;
    DWORD signalError = ERROR_SUCCESS;
    uint64_t launchedAt = 0, stopAt = 0, allowedMs = deadlineMs;

    DWORD terminateOwned() noexcept
    {
        // Direct termination is limited to this never-resumed suspended child
        // when assignment to the private job failed during bootstrap.
        if (assigned)
        {
            if (job && TerminateJobObject(job, forcedExit)) return ERROR_SUCCESS;
        }
        else if (process && TerminateProcess(process, forcedExit)) return ERROR_SUCCESS;
        return nativeError();
    }
    void abortBootstrap() noexcept
    {
        snapshot.active = true;
        snapshot.finished = false;
        snapshot.forced = true;
        stopRequested = forceIssued = true;
        stopAt = GetTickCount64();
        const auto error = terminateOwned();
        if (!snapshot.winError && error) snapshot.winError = error;
        if (error && assigned && job && CloseHandle(job)) job = nullptr;
    }
    void closeOwned(bool abortChild) noexcept
    {
        if (abortChild && process && !assigned) TerminateProcess(process, forcedExit);
        // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE is the final non-waiting fallback
        // for this private job only; no PID lookup or foreign process target.
        if (job) { CloseHandle(job); job = nullptr; }
        if (process) { CloseHandle(process); process = nullptr; }
        if (stop) { CloseHandle(stop); stop = nullptr; }
        assigned = false;
    }
    ~State() { closeOwned(true); }
#endif
};

LoopbackProbeProcess::LoopbackProbeProcess() = default;
LoopbackProbeProcess::~LoopbackProbeProcess()
{
    requestStop();
}
bool LoopbackProbeProcess::active() const noexcept
{
    return state && state->snapshot.active;
}
bool LoopbackProbeProcess::start(const juce::File& sameApp, const juce::StringArray& probeArgs)
try
{
    if (active()) return false;
    state = std::make_unique<State>();
    auto& owner = *state;
#if JUCE_WINDOWS
    owner.allowedMs = probeArgs.contains("--rack-snapshot") ? 35000 : deadlineMs;
#endif
    const auto fail = [&](uint32_t code, const juce::String& error)
    {
        owner.snapshot.winError = code;
#if JUCE_WINDOWS
        if (owner.process) owner.abortBootstrap();
        else owner.closeOwned(false);
#endif
        if (!owner.snapshot.active) owner.snapshot.finished = true;
        owner.snapshot.error = error;
        return false;
    };
#if JUCE_WINDOWS
    if (!validArguments(probeArgs) || !sameApp.existsAsFile()
        || sameApp != juce::File::getSpecialLocation(juce::File::currentExecutableFile))
        return fail(ERROR_INVALID_PARAMETER, "Digital-loopback arguments or same-application identity are invalid.");

    const auto eventName = "Local\\YourRackLoopbackStop-" + juce::String(GetCurrentProcessId())
        + "-" + juce::Uuid().toString().removeCharacters("-");
    SetLastError(ERROR_SUCCESS);
    owner.stop = CreateEventW(nullptr, TRUE, FALSE, eventName.toWideCharPointer());
    const auto eventError = GetLastError();
    if (!owner.stop || eventError == ERROR_ALREADY_EXISTS)
        return fail(eventError ? eventError : ERROR_GEN_FAILURE, "Could not create the private digital-loopback cancel event.");

    owner.job = CreateJobObjectW(nullptr, nullptr);
    if (!owner.job) return fail(nativeError(), "Could not create the private digital-loopback job.");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(owner.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail(nativeError(), "Could not contain the digital-loopback helper.");

    auto command = quote(sameApp.getFullPathName()) + L" --digital-loopback";
    for (const auto& arg : probeArgs) command += L" " + quote(arg);
    command += L" --cancel-event " + quote(eventName);
    if (command.size() >= 32767)
        return fail(ERROR_INVALID_PARAMETER, "Digital-loopback command exceeds the Windows limit.");

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    // Null lpDesktop preserves the parent's desktop, including private native
    // test desktops. No handles are inherited and no shell is involved.
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(sameApp.getFullPathName().toWideCharPointer(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &child))
        return fail(nativeError(), "Could not start the same-application digital-loopback helper.");

    owner.process = child.hProcess;
    owner.snapshot.processId = child.dwProcessId;
    owner.snapshot.active = true;
    owner.launchedAt = GetTickCount64();
    owner.assigned = AssignProcessToJobObject(owner.job, owner.process) != FALSE;
    const auto assignmentError = owner.assigned ? ERROR_SUCCESS : nativeError();
    const bool resumed = owner.assigned && ResumeThread(child.hThread) != static_cast<DWORD>(-1);
    const auto resumeError = resumed ? ERROR_SUCCESS : owner.assigned ? nativeError() : assignmentError;
    CloseHandle(child.hThread);
    if (!resumed)
        return fail(resumeError, "Could not contain and resume the digital-loopback helper.");
    return true;
#else
    juce::ignoreUnused(sameApp, probeArgs);
    return fail(0, "The native digital-loopback helper is available only on Windows.");
#endif
}
catch (...)
{
    if (state)
    {
#if JUCE_WINDOWS
        if (state->process) state->abortBootstrap();
        else state->closeOwned(false);
#endif
        if (!state->snapshot.active) state->snapshot.finished = true;
        try { state->snapshot.error = "Could not prepare the private digital-loopback helper."; }
        catch (...) {} // Preserve native ownership even if error text allocation fails.
    }
    return false;
}
void LoopbackProbeProcess::requestStop() noexcept
{
#if JUCE_WINDOWS
    if (!active()) return;
    auto& owner = *state;
    owner.snapshot.cancelled = true;
    if (!owner.stopRequested)
    {
        owner.stopRequested = true;
        owner.stopAt = GetTickCount64();
    }
    if (owner.stop && !SetEvent(owner.stop) && !owner.signalError) owner.signalError = nativeError();
#endif
}
LoopbackProbeProcess::Snapshot LoopbackProbeProcess::poll()
{
    if (!state) return {};
#if JUCE_WINDOWS
    auto& owner = *state;
    if (owner.snapshot.active)
    {
        const auto status = WaitForSingleObject(owner.process, 0);
        if (status == WAIT_OBJECT_0)
        {
            DWORD code = 0;
            owner.snapshot.exitCodeValid = GetExitCodeProcess(owner.process, &code) != FALSE;
            if (!owner.snapshot.exitCodeValid)
            {
                owner.snapshot.winError = nativeError();
                owner.snapshot.error = "Could not read the retained digital-loopback helper exit code.";
            }
            owner.snapshot.exitCode = code;
            owner.snapshot.cancelled = owner.snapshot.cancelled || (owner.snapshot.exitCodeValid && code == cancelledExit);
            if (owner.assigned && owner.job)
            {
                JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
                if (!QueryInformationJobObject(owner.job, JobObjectBasicAccountingInformation,
                    &accounting, sizeof(accounting), nullptr))
                {
                    owner.snapshot.forced = true;
                    owner.snapshot.winError = nativeError();
                    owner.snapshot.error = "Private digital-loopback job cleanup could not be confirmed before close.";
                }
                else if (accounting.ActiveProcesses)
                {
                    owner.snapshot.forced = true;
                    owner.snapshot.error = "Digital-loopback descendants remained and required private-job cleanup.";
                }
            }
            owner.snapshot.active = false;
            owner.snapshot.finished = true;
            if (owner.snapshot.exitCodeValid && code != 0 && code != cancelledExit && owner.snapshot.error.isEmpty())
                owner.snapshot.error = "Digital-loopback helper failed (native exit " + juce::String(code) + ").";
            if (owner.signalError && owner.snapshot.error.isEmpty())
            {
                owner.snapshot.winError = owner.signalError;
                owner.snapshot.error = "The digital-loopback cancel event could not be signalled.";
            }
            owner.closeOwned(false);
        }
        else
        {
            if (status != WAIT_TIMEOUT)
            {
                owner.snapshot.winError = status == WAIT_FAILED ? nativeError() : ERROR_GEN_FAILURE;
                owner.snapshot.error = "The retained digital-loopback helper could not be queried.";
                requestStop();
            }
            const auto now = GetTickCount64();
            if (!owner.stopRequested && now - owner.launchedAt >= owner.allowedMs)
            {
                owner.snapshot.winError = ERROR_TIMEOUT;
                owner.snapshot.error = "The digital-loopback helper exceeded its deadline; cancellation was requested.";
                requestStop();
            }
            if (owner.stopRequested && !owner.forceIssued && now >= owner.stopAt && now - owner.stopAt >= stopGraceMs)
            {
                owner.forceIssued = true;
                owner.snapshot.forced = true;
                const auto error = owner.terminateOwned();
                if (error)
                {
                    owner.snapshot.winError = error;
                    owner.snapshot.error = "Could not terminate the private digital-loopback job.";
                    // Closing our sole private job handle is the final bounded
                    // fallback. Retain the exact process until a later poll.
                    if (owner.assigned && owner.job && CloseHandle(owner.job)) owner.job = nullptr;
                }
                else
                {
                    owner.snapshot.winError = ERROR_TIMEOUT;
                    owner.snapshot.error = "The digital-loopback helper required forced cleanup after cancellation.";
                }
            }
        }
    }
#endif
    return state->snapshot;
}
}
