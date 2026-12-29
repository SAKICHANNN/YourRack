#include "WorkerControl.h"
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

namespace aura::control
{
namespace
{
bool localName(const std::wstring& name) noexcept
{
    return name.size() > 6 && name.size() <= MAX_PATH && name.compare(0, 6, L"Local\\") == 0
        && name.find(L'\0') == std::wstring::npos && name.find(L'\\', 6) == std::wstring::npos;
}
uint64_t creationTime(HANDLE process) noexcept
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
DWORD verifyWorker(HANDLE process, DWORD expectedPid, uint64_t& created) noexcept
{
    const DWORD pid = GetProcessId(process);
    if (!pid) return GetLastError();
    if (pid != expectedPid) return ERROR_INVALID_DATA;
    created = creationTime(process);
    if (!created) { const DWORD error = GetLastError(); return error ? error : ERROR_INVALID_DATA; }
    const DWORD wait = WaitForSingleObject(process, 0);
    if (wait == WAIT_FAILED) return GetLastError();
    return wait == WAIT_TIMEOUT ? ERROR_SUCCESS : ERROR_PROCESS_ABORTED;
}
bool boundedName(const char (&name)[nameBytes]) noexcept
{ return std::memchr(name, '\0', nameBytes) != nullptr; }
bool finiteRange(double value, double minimum, double maximum) noexcept
{ return std::isfinite(value) && value >= minimum && value <= maximum; }
bool laneValid(const LaneView& lane) noexcept
{
    if (!boundedName(lane.name) || !finiteRange(lane.gainDb, -60, 18) || !finiteRange(lane.pan, -1, 1)
        || !std::isfinite(lane.peak) || lane.peak < 0 || (lane.flags & ~(3u | channelAuditionFlag)) || lane.slotCount > maxSlots || lane.latency > maximumLatency)
        return false;
    for (uint32_t i = 0; i < lane.slotCount; ++i)
        if (!boundedName(lane.slots[i].name) || (lane.slots[i].flags & ~7u) || lane.slots[i].latency > maximumLatency
            || !finiteRange(lane.slots[i].gainDb, -60, 18) || !finiteRange(lane.slots[i].hostMix, 0, 1)
            || !std::isfinite(lane.slots[i].peak) || lane.slots[i].peak < 0) return false;
    return true;
}
}
Mapping::~Mapping() { close(); }
bool Mapping::fail(DWORD error) noexcept
{
    // Preserve the operation's cause after cleanup calls can change LastError.
    close(); lastError = error ? error : ERROR_GEN_FAILURE; SetLastError(lastError); return false;
}
bool Mapping::close() noexcept
{
    DWORD error = ERROR_SUCCESS;
    if (server && data) publish(data->ready, 2);
    if (data)
    {
        if (UnmapViewOfFile(data)) data = nullptr;
        else error = GetLastError();
    }
    if (handle)
    {
        if (CloseHandle(handle)) handle = nullptr;
        else if (!error) error = GetLastError();
    }
    if (!data && !handle) server = false;
    lastError = error; if (error) SetLastError(error);
    return !error && !data && !handle;
}
bool Mapping::create(const std::wstring& name, DWORD routerPid)
{
    if (data || handle) { lastError = ERROR_ALREADY_EXISTS; SetLastError(lastError); return false; }
    if (!localName(name) || !routerPid) return fail(ERROR_INVALID_PARAMETER);
    const auto created = creationTime(GetCurrentProcess());
    if (!created) return fail(GetLastError());
    handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name.c_str());
    if (!handle) return fail(GetLastError());
    const DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS) return fail(error); // Never map/initialize a foreign object.
    data = static_cast<Shared*>(MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!data) return fail(GetLastError());
    if (reinterpret_cast<uintptr_t>(data) % alignof(Shared)) return fail(ERROR_INVALID_ADDRESS);
    new (data) Shared{};
    data->signature = magic; data->protocol = protocol; data->bytes = sizeof(Shared);
    data->routerPid = routerPid; data->workerPid = GetCurrentProcessId(); data->workerCreated = created;
    server = true;
    publish(data->ready, 1); // Release/full fence after all immutable metadata and zeroed rings.
    lastError = ERROR_SUCCESS; return true;
}
bool Mapping::open(const std::wstring& name, DWORD routerPid, DWORD workerPid, HANDLE verifiedWorker)
{
    if (data || handle) { lastError = ERROR_ALREADY_EXISTS; SetLastError(lastError); return false; }
    if (!localName(name) || !routerPid || !workerPid || !verifiedWorker) return fail(ERROR_INVALID_PARAMETER);
    uint64_t created = 0;
    const DWORD identityError = verifyWorker(verifiedWorker, workerPid, created);
    if (identityError) return fail(identityError);
    handle = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    if (!handle) return fail(GetLastError());
    // Mapping a fixed full ABI span fails for an undersized section before any
    // header access. Header bytes then pins the advertised protocol/layout.
    data = static_cast<Shared*>(MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!data) return fail(GetLastError());
    if (reinterpret_cast<uintptr_t>(data) % alignof(Shared) || acquire(data->ready) != 1
        || data->signature != magic || data->protocol != protocol || data->bytes != sizeof(Shared) || data->reserved
        || data->routerPid != routerPid || data->workerPid != workerPid || data->workerCreated != created)
        return fail(ERROR_INVALID_DATA);
    if (InterlockedCompareExchange(&data->clientPid, std::bit_cast<LONG>(GetCurrentProcessId()), 0) != 0)
        return fail(ERROR_BUSY);
    // Once claimed, never clear clientPid even if shutdown wins this race.
    const DWORD finalIdentity = verifyWorker(verifiedWorker, workerPid, created);
    if (finalIdentity || acquire(data->ready) != 1 || data->workerCreated != created)
        return fail(finalIdentity ? finalIdentity : ERROR_PROCESS_ABORTED);
    lastError = ERROR_SUCCESS; return true;
}
DWORD validateSnapshot(const Snapshot& state) noexcept
{
    if (!state.revision || !state.laneCount || state.laneCount > maxLanes || state.latency > maximumLatency
        || !finiteRange(state.sourceGainDb, -60, 18) || !std::isfinite(state.sourcePeak) || state.sourcePeak < 0
        || !std::isfinite(state.inputPeak) || state.inputPeak < 0 || !std::isfinite(state.outputPeak) || state.outputPeak < 0
        || (state.flags & ~(7u | shortTermMatchFlag | differenceAuditionFlag)))
        return ERROR_INVALID_DATA;
    const auto& meters = state.meters;
    if (meters.available > 1) return ERROR_INVALID_DATA;
    const auto validDisplay = [&meters](float value) {
        return std::isfinite(value) && value >= 0 && (meters.available || value == 0);
    };
    if (!validDisplay(meters.input) || !validDisplay(meters.output) || !validDisplay(meters.source)) return ERROR_INVALID_DATA;
    for (uint32_t lane = 0; lane <= maxLanes; ++lane) {
        if (!validDisplay(meters.lanes[lane])) return ERROR_INVALID_DATA;
        for (const auto value : meters.slots[lane]) if (!validDisplay(value)) return ERROR_INVALID_DATA;
    }
    const auto& time = state.processingTime;
    if (!std::isfinite(time.meanPercent) || !std::isfinite(time.peakPercent)
        || !std::isfinite(time.lastMilliseconds) || !std::isfinite(time.blockMilliseconds)
        || time.meanPercent < 0 || time.peakPercent < 0 || time.lastMilliseconds < 0 || time.blockMilliseconds < 0
        || (time.blocks ? time.blockMilliseconds <= 0 || time.blockMilliseconds > 32 || !time.completedQpc
                || time.completedQpc > uint64_t(std::numeric_limits<int64_t>::max())
            : time.meanPercent != 0 || time.peakPercent != 0 || time.lastMilliseconds != 0 || time.blockMilliseconds != 0 || time.completedQpc != 0))
        return ERROR_INVALID_DATA;
    const auto& rms = state.rms;
    if (rms.phase > 4 || rms.issue > 8 || !std::isfinite(rms.referenceRms) || rms.referenceRms < 0
        || !std::isfinite(rms.wetRms) || rms.wetRms < 0 || !std::isfinite(rms.differenceDb)
        || !finiteRange(rms.wetTrimDb, -12, 0) || !finiteRange(rms.referenceTrimDb, -12, 0)) return ERROR_INVALID_DATA;
    uint32_t auditions = 0;
    for (uint32_t i = 0; i < state.laneCount; ++i)
    {
        if (!laneValid(state.lanes[i])) return ERROR_INVALID_DATA;
        auditions += (state.lanes[i].flags & channelAuditionFlag) != 0;
    }
    const bool reference = (state.flags & 4u) != 0, difference = (state.flags & differenceAuditionFlag) != 0;
    if (auditions > 1 || (reference && difference) || (auditions && (reference || difference))
        || (state.lanes[masterLane].flags & channelAuditionFlag)) return ERROR_INVALID_DATA;
    return laneValid(state.lanes[masterLane]) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
DWORD validateCommand(const Command& command, const Snapshot& state, uint64_t previousSequence) noexcept
{
    if (validateSnapshot(state) || previousSequence == std::numeric_limits<uint64_t>::max()
        || !command.sequence || command.sequence != previousSequence + 1) return ERROR_INVALID_DATA;
    if ((command.lane >= state.laneCount && command.lane != masterLane) || !std::isfinite(command.value)) return ERROR_INVALID_PARAMETER;
    switch (command.op)
    {
    case Op::channelAudition:
        return command.slot == 0 && (command.value == 0
            || (command.value == 1 && command.lane != masterLane)) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::referenceInput:
    case Op::differenceAudition:
    case Op::loudnessMeasure:
        return command.lane == masterLane && command.slot == 0 && (command.value == 0 || command.value == 1) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::rmsMeasure:
    case Op::rmsApply:
    case Op::rmsReset:
    case Op::save:
        return command.lane == masterLane && command.slot == 0 && command.value == 0 ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::sourceGainDb:
        return command.lane == masterLane && command.slot == 0 && finiteRange(command.value, -60, 18) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::nodeGainDb:
        return command.slot < state.lanes[command.lane].slotCount && finiteRange(command.value, -60, 18) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::hostMix:
        return command.slot < state.lanes[command.lane].slotCount && finiteRange(command.value, 0, 1) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::gainDb: return finiteRange(command.value, -60, 18) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::pan: return command.lane != masterLane && finiteRange(command.value, -1, 1) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::solo: if (command.lane == masterLane) return ERROR_INVALID_PARAMETER; [[fallthrough]];
    case Op::mute:
    case Op::protection: return command.value == 0 || command.value == 1 ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    case Op::bypass:
    case Op::editor:
        return command.slot < state.lanes[command.lane].slotCount && (command.value == 0 || command.value == 1) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
    }
    return ERROR_INVALID_PARAMETER;
}
}
