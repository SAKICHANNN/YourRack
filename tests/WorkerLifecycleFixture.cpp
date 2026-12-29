#include "transport/SharedTransport.h"
#include <cmath>
#include <filesystem>
#include <string>

// Test-only executable. Copies with fixed basenames select lifecycle failures;
// the production owner still passes only its normal mapping name argument.
int wmain(int argc, wchar_t** argv)
{
    using namespace aura::transport;
    if (argc == 2 && std::wstring(argv[1]) == L"--owned-descendant")
    { Sleep(INFINITE); return 0; }
    if (argc != 2) return 2;
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, 32768);
    if (!length || length >= 32768) return 4;
    const auto stem = std::filesystem::path(path).stem().wstring();
    const auto separator = stem.rfind(L'-');
    if (separator == std::wstring::npos) return 5;
    const auto mode = stem.substr(separator + 1);
    Mapping mapping;
    if (!mapping.open(argv[1], false)) return 3;
    auto& shared = *mapping.data;
    if (mode == L"startuphang") { Sleep(INFINITE); return 0; }
    if (mode == L"exit259") ExitProcess(259);
    if (mode == L"ready2" || mode == L"errorfull")
    {
        if (mode == L"errorfull") std::memset(shared.initializationError, 'x', sizeof(shared.initializationError));
        else std::memcpy(shared.initializationError, "fixture initialization failure", 31);
        InterlockedExchange(&shared.ready, 2);
    }
    else if (mode == L"ready3") InterlockedExchange(&shared.ready, 3);
    else
    {
        if (mode == L"badheader") shared.signature ^= 1;
        if (mode == L"badprotocol") shared.protocol = 3;
        if (mode == L"baddeclared") shared.sampleRate = 32000;
        if (mode == L"latency") shared.latencySamples = 262145;
        shared.preparedSampleRate = mode == L"badprepared" ? (shared.sampleRate == 44100 ? 48000u : 44100u) : shared.sampleRate;
        shared.historyKind = HistoryKind::finite;
        shared.historySamples = shared.warmupCoverageSamples = shared.latencySamples;
        if (mode == L"badkind") shared.historyKind = static_cast<HistoryKind>(3);
        if (mode == L"unpreparedhistory") shared.historyKind = HistoryKind::unprepared;
        if (mode == L"finitehistory") shared.historySamples = 1;
        if (mode == L"unknownhistory") { shared.historyKind = HistoryKind::unknown; shared.historySamples = 1; }
        if (mode == L"belowcoverage") { shared.latencySamples = 256; shared.historySamples = shared.warmupCoverageSamples = 0; }
        if (mode == L"overcoverage") shared.historySamples = shared.warmupCoverageSamples = maximumWarmupCoverage + 1;
        InterlockedExchange(&shared.ready, 1);
    }
    if (mode == L"descendant")
    {
        std::wstring command = L"\"" + std::wstring(path) + L"\" --owned-descendant";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &startup, &child)) return 6;
        Packet result; result.count = 1; result.sequence = child.dwProcessId;
        CloseHandle(child.hThread); CloseHandle(child.hProcess);
        if (!push(shared.output, result)) return 8;
    }
    Packet packet;
    HWND stopOwnerWindow = nullptr;
    const bool sentStop = mode == L"sentstop" || mode == L"senthang";
    auto validStopOwner = [&]
    {
        DWORD ownerPid = 0;
        return stopOwnerWindow && IsWindow(stopOwnerWindow)
            && GetWindowThreadProcessId(stopOwnerWindow, &ownerPid) && ownerPid == shared.ownerPid;
    };
    while (!acquire(shared.stop))
    {
        if (!pop(shared.input, packet)) { Sleep(1); continue; }
        InterlockedExchange(&shared.active, 1);
        if (mode == L"processinghang") { Sleep(INFINITE); return 0; }
        if (mode == L"crash86") ExitProcess(86);
        if (mode == L"mutatedeclared") shared.sampleRate = shared.sampleRate == 44100 ? 96000u : 44100u;
        if (mode == L"mutateprepared") shared.preparedSampleRate = shared.sampleRate == 44100 ? 96000u : 44100u;
        if (mode == L"mutatehistory") shared.historySamples = shared.warmupCoverageSamples = 1;
        if (mode == L"mutatekind") shared.historyKind = HistoryKind::unknown;
        if (mode == L"mutatelatency") { shared.latencySamples = 1; shared.historySamples = shared.warmupCoverageSamples = 1; }
        if (sentStop)
        {
            // Synthetic HWND data exists only in this basename-selected fixture;
            // neither the production packet contract nor its ABI is changed.
            stopOwnerWindow = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(packet.sequence));
            packet.flags = validStopOwner() ? 0u : ERROR_INVALID_WINDOW_HANDLE;
        }
        else if (mode == L"inherit")
        {
            // The parent provides the value of its deliberately inheritable
            // event HANDLE. FALSE bInheritHandles must prevent SetEvent here.
            packet.flags = SetEvent(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(packet.sequence))) ? 1u : 0u;
        }
        else for (auto& channel : packet.audio)
            for (uint32_t i = 0; i < packet.count; ++i)
                channel[i] = std::isfinite(channel[i]) ? channel[i] * .5f : 0.0f;
        if (!push(shared.output, packet)) return 8;
        InterlockedExchange(&shared.active, 0);
    }
    if (mode == L"slowstop") Sleep(1500);
    if (mode == L"hangstop") Sleep(INFINITE);
    if (sentStop)
    {
        constexpr UINT sentStopMessage = WM_APP + 73;
        constexpr LRESULT sentStopReply = 0x4a11;
        const auto trafficDeadline = GetTickCount64() + 1500;
        for (unsigned i = 0; i < 80; ++i)
        {
            // Verify the current HWND owner immediately before each send. The
            // test keeps that window alive until its exact child exit barrier.
            if (!validStopOwner()) return 19;
            if (SendMessageW(stopOwnerWindow, sentStopMessage, GetCurrentProcessId(), 0) != sentStopReply) return 20;
            if (mode == L"sentstop") break;
            if (GetTickCount64() >= trafficDeadline) break;
            Sleep(20);
        }
        if (mode == L"senthang") { Sleep(INFINITE); return 0; }
    }
    if (mode == L"stoperror")
    {
        std::memcpy(shared.initializationError, "fixture failure during stop", 28);
        InterlockedExchange(&shared.ready, 2);
        return 23;
    }
    // Publish contradictory metadata during grace. Prepared remains immutable
    // after acknowledgement even if the worker clears ready on normal exit.
    if (mode == L"stopdeclared") shared.sampleRate = shared.sampleRate == 44100 ? 96000u : 44100u;
    if (mode == L"stopprepared") shared.preparedSampleRate = shared.sampleRate == 44100 ? 96000u : 44100u;
    if (mode == L"stophistory") shared.historySamples = shared.warmupCoverageSamples = 1;
    if (mode == L"stopkind") shared.historyKind = HistoryKind::unknown;
    if (mode == L"stoplatency") { shared.latencySamples = 1; shared.historySamples = shared.warmupCoverageSamples = 1; }
    if (mode == L"stopdeclared") return 0;
    if (mode != L"ready2" && mode != L"errorfull" && mode != L"ready3") InterlockedExchange(&shared.ready, 0);
    return 0;
}
