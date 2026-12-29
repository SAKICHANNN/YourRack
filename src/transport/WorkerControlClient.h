#pragma once
#include <juce_core/juce_core.h>
#include "RouteProcess.h"
#include "WorkerControl.h"
#include <deque>
#include <algorithm>

namespace aura
{
// Desktop message-thread endpoint. It never instantiates an audio processor.
class WorkerControlClient
{
public:
    enum class SavePhase { idle, pending, succeeded, failed, unknown };
    struct SaveResult
    {
        SavePhase phase = SavePhase::idle;
        uint64_t sequence = 0;
        DWORD workerPid = 0;
        uint64_t workerCreated = 0;
        DWORD error = ERROR_SUCCESS;
    };
    ~WorkerControlClient() { close(); }
    bool attach(const RouteProcess::Snapshot& owner, const RouteProcess& route)
    {
        if (worker || owner.phase != RouteProcess::Phase::active) return connected();
        const auto name = owner.routeStatus["workerControl"].toString();
        const auto id = owner.routeStatus["workerPid"];
        if (!name.startsWith("Local\\AuraDsp-") || !name.endsWith("-Control") || name.length() > 200
            || (!id.isInt() && !id.isInt64()) || static_cast<juce::int64>(id) <= 0 || static_cast<juce::int64>(id) > MAXDWORD) return false;
        HANDLE candidate = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
            static_cast<DWORD>(static_cast<juce::int64>(id)));
        if (!candidate) return false;
        bool member = false;
        if (route.queryJobMembership(candidate, member) || !member
            || !channel.open(std::wstring(name.toWideCharPointer()), owner.processId,
                static_cast<DWORD>(static_cast<juce::int64>(id)), candidate))
        { CloseHandle(candidate); return false; }
        worker = candidate; attached(); poll(); return true;
    }
    bool attachVerified(const std::wstring& name, DWORD routerPid, DWORD workerId, HANDLE exactWorker)
    {
        // Integration harness owns this exact child. Production uses attach's
        // parent RouteProcess membership check; no UI bypass calls this method.
        if (worker || !DuplicateHandle(GetCurrentProcess(), exactWorker, GetCurrentProcess(), &worker,
            PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0)) return false;
        if (!channel.open(name, routerPid, workerId, worker)) { CloseHandle(worker); worker = nullptr; return false; }
        attached(); poll(); return true;
    }
    void close()
    {
        readClosedSaveRejection();
        saveUnknown(ERROR_OPERATION_ABORTED);
        channel.close(); if (worker) CloseHandle(worker); worker = nullptr; workerPid = 0;
        workerCreated = 0; state = {}; pending.clear(); nextSequence = 1; lastReplyAt = 0; error.clear(); editorHostBound = false;
        processingTimeFrequency = 0;
    }
    bool connected() const
    {
        return worker && channel.data && WaitForSingleObject(worker, 0) == WAIT_TIMEOUT
            && control::acquire(channel.data->ready) == 1;
    }
    bool current() const { return connected() && state.revision && GetTickCount64() - lastReplyAt < 1500; }
    control::ProcessingTimeView processingTime() const noexcept
    {
        // Receipt time cannot establish DSP completion age: a valid reply may
        // have waited in the ring while the desktop was busy. state itself was
        // validated by poll(); use its lossless same-host completion timestamp.
        if (!current() || processingTimeFrequency <= 0 || !state.processingTime.blocks) return {};
        LARGE_INTEGER now{};
        if (!QueryPerformanceCounter(&now) || now.QuadPart < 0
            || !state.processingTime.completedQpc || state.processingTime.completedQpc > uint64_t(now.QuadPart)
            || double(uint64_t(now.QuadPart) - state.processingTime.completedQpc) / double(processingTimeFrequency) > 1.5) return {};
        return state.processingTime;
    }
    DWORD attachedPid() const noexcept { return workerPid; }
    uint64_t attachedCreated() const noexcept { return workerCreated; }
    HANDLE retainAttachedWorker() const noexcept
    {
        HANDLE result = nullptr;
        return connected() && DuplicateHandle(GetCurrentProcess(), worker, GetCurrentProcess(), &result,
            PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0) ? result : nullptr;
    }
    bool bindEditorHost(const control::EditorHost& host)
    {
        if (!current() || savePending() || !pending.empty() || editorHostBound || !host.hwnd
            || host.hwnd > UINTPTR_MAX || host.ownerPid != GetCurrentProcessId() || host.reserved
            || !control::validEditorNonce(host.nonce)) return false;
        const auto window = reinterpret_cast<HWND>(static_cast<uintptr_t>(host.hwnd)); DWORD pid = 0;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!IsWindow(window) || !GetWindowThreadProcessId(window, &pid) || pid != host.ownerPid
            || !GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)
            || host.ownerCreated != ((uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime)) return false;
        channel.data->editorHost = host;
        control::publish(channel.data->editorHostReady, 1);
        editorHostBound = true;
        return true;
    }
    void poll()
    {
        if (!connected())
        {
            readClosedSaveRejection();
            saveUnknown(ERROR_BROKEN_PIPE);
            return;
        }
        control::Reply reply{};
        for (uint32_t i = 0; i < control::capacity && control::pop(channel.data->replies, reply); ++i)
        {
            if (control::validateSnapshot(reply.state))
            { error = "Invalid worker control snapshot."; continue; }
            const auto& surface = reply.state.editor;
            const bool invalidSurface = surface.reserved || (surface.hwnd
                && (!editorHostBound || surface.hwnd > UINTPTR_MAX || surface.error
                    || !control::validEditorNonce(surface.nonce) || surface.nonce != channel.data->editorHost.nonce
                    || (surface.lane >= reply.state.laneCount && surface.lane != control::masterLane)
                    || surface.slot >= control::maxSlots
                    || surface.slot >= reply.state.lanes[surface.lane].slotCount));
            if (invalidSurface || reply.state.revision <= state.revision)
            { error = "Invalid or stale worker control snapshot."; continue; }
            if (reply.sequence)
            {
                if (pending.empty() || pending.front().sequence != reply.sequence)
                { error = "Worker control acknowledgement mismatch."; continue; }
                if (pending.front().op == control::Op::save)
                {
                    if (save.phase != SavePhase::pending || save.sequence != reply.sequence)
                    { error = "Worker save acknowledgement mismatch."; continue; }
                    save.phase = reply.error ? SavePhase::failed : SavePhase::succeeded;
                    save.error = reply.error;
                }
                pending.pop_front(); error = reply.error ? "Worker rejected command: " + juce::String(reply.error) : juce::String();
            }
            else if (reply.error) { error = "Invalid worker telemetry."; continue; }
            state = reply.state; lastReplyAt = GetTickCount64();
        }
    }
    bool send(control::Command command)
    {
        if (savePending())
        { error = "Worker session save is awaiting acknowledgement."; return false; }
        // A busy desktop may delay its timer while valid worker replies queue.
        // Read them before rejecting the user's next action as disconnected.
        if (!current()) poll();
        if (!current() || pending.size() >= control::capacity || nextSequence == UINT64_MAX)
        { error = "Worker control unavailable or awaiting acknowledgement."; return false; }
        command.sequence = nextSequence;
        if (control::validateCommand(command, state, nextSequence - 1))
        { error = "Invalid mixer target or value."; return false; }
        // Allocate the local intent before publishing. An allocation failure
        // cannot leave an untracked command running in the worker.
        pending.push_back({nextSequence, command.op});
        if (!control::push(channel.data->commands, command))
        { pending.pop_back(); error = "Worker command queue full; retry after acknowledgement."; return false; }
        if (command.op == control::Op::save)
            save = {SavePhase::pending, nextSequence, workerPid, workerCreated, ERROR_SUCCESS};
        ++nextSequence; return true;
    }
    bool requestSave() { return send({0, control::Op::save, control::masterLane, 0, 0}); }
    const SaveResult& saveResult() const { return save; }
    bool savePending() const { return save.phase == SavePhase::pending; }
    const control::Snapshot& snapshot() const { return state; }
    const juce::String& lastError() const { return error; }
    size_t pendingCount() const { return pending.size(); }
    bool hasPending(control::Op op) const
    { return std::any_of(pending.begin(), pending.end(), [op](const auto& item) { return item.op == op; }); }
private:
    struct Pending { uint64_t sequence; control::Op op; };
    void attached()
    {
        workerPid = channel.data->workerPid; workerCreated = channel.data->workerCreated;
        LARGE_INTEGER frequency{};
        processingTimeFrequency = QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0 ? frequency.QuadPart : 0;
        state = {}; pending.clear(); nextSequence = 1; lastReplyAt = 0; error.clear(); save = {}; editorHostBound = false;
    }
    void saveUnknown(DWORD cause)
    {
        if (savePending()) { save.phase = SavePhase::unknown; save.error = cause; }
    }
    void readClosedSaveRejection()
    {
        // A worker can reject a save and immediately close its mapping when a
        // plugin requests reprepare. The mapped ring remains readable; ready2
        // is the server's terminal publication. Accept only a rejection for
        // the save we sent to this worker. Closed workers cannot confirm success.
        if (!savePending() || !channel.data || control::acquire(channel.data->ready) != 2) return;
        control::Reply reply{};
        for (uint32_t i = 0; i < control::capacity && control::pop(channel.data->replies, reply); ++i)
        {
            if (reply.sequence != save.sequence || !reply.error || reply.state.revision <= state.revision
                || control::validateSnapshot(reply.state)) continue;
            save.phase = SavePhase::failed;
            save.error = reply.error;
            return;
        }
    }
    control::Mapping channel;
    HANDLE worker = nullptr;
    DWORD workerPid = 0;
    uint64_t workerCreated = 0;
    control::Snapshot state{};
    std::deque<Pending> pending;
    SaveResult save;
    uint64_t nextSequence = 1, lastReplyAt = 0;
    int64_t processingTimeFrequency = 0;
    juce::String error;
    bool editorHostBound = false;
};
}
