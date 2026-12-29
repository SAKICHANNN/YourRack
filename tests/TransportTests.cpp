#include "transport/SharedTransport.h"
#include "transport/DeadlinePipeline.h"
#include "transport/ClockBridge.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

using namespace aura::transport;
struct Child
{
    PROCESS_INFORMATION process{};
    HANDLE job = nullptr;
    ~Child()
    {
        if (process.hProcess)
        {
            // Only our explicit CreateProcess child is eligible for termination.
            if (WaitForSingleObject(process.hProcess, 1000) == WAIT_TIMEOUT)
                TerminateProcess(process.hProcess, 99);
            WaitForSingleObject(process.hProcess, 1000);
            CloseHandle(process.hProcess);
            CloseHandle(process.hThread);
        }
        if (job) CloseHandle(job);
    }
    bool start(const std::wstring &exe, const std::wstring &mapping, const std::wstring &session = {})
    {
        // These are exclusively owned fixture/graph test children. If an outer
        // timeout terminates this harness, closing its job kills its descendants
        // too. Create suspended so a child cannot escape before assignment.
        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return false;
        auto command = L"\"" + exe + L"\" \"" + mapping + L"\"";
        if (!session.empty())
            command = L"\"" + exe + L"\" --dsp-worker \"" + mapping + L"\" \"" + session + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                            nullptr, nullptr, &startup, &process)) return false;
        if (!AssignProcessToJobObject(job, process.hProcess) || ResumeThread(process.hThread) == static_cast<DWORD>(-1))
        { TerminateProcess(process.hProcess, 99); return false; }
        return true;
    }
};
template <class F> bool awaitTest(F predicate, DWORD timeout = 2000, DWORD pollSleep = 1)
{
    const auto start = GetTickCount64();
    while (!predicate())
    {
        if (GetTickCount64() - start >= timeout)
            return false;
        Sleep(pollSleep); // Test harness only, never the transport consumer.
    }
    return true;
}
int wmain(int argc, wchar_t **argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--abi")
    {
        std::cout << "{\"version\":" << version << ",\"bytes\":" << sizeof(Shared)
                  << ",\"readyOffset\":" << offsetof(Shared, ready) << ",\"stopOffset\":" << offsetof(Shared, stop)
                  << ",\"ownerOffset\":" << offsetof(Shared, ownerPid) << "}\n";
        return 0;
    }
    if (argc != 3 && argc != 4 && argc != 5)
        return 2;
    const bool graph = argc >= 4;
    const bool expectInitFailure = argc == 5 && std::wstring(argv[4]) == L"expect-init-failure";
    const std::wstring session = graph ? argv[3] : L"";
    std::vector<std::pair<std::string, bool>> cases;
    auto check = [&](const char *name, bool passed) { cases.emplace_back(name, passed); };
    auto name = L"Local\\AuraProbe-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64());
    Mapping mapping;
    if (!mapping.open(name, true))
        return 3;
    auto &s = *mapping.data;
    Child child;
    if (!child.start(argv[1], name, session))
        return 4;
    const bool handshakeCompleted = awaitTest(
        [&]
        {
            DWORD childExit = STILL_ACTIVE;
            GetExitCodeProcess(child.process.hProcess, &childExit);
            return acquire(s.ready) != 0 || childExit != STILL_ACTIVE;
        });
    if (expectInitFailure)
    {
        DWORD exit = 0;
        const bool stopped = WaitForSingleObject(child.process.hProcess, 2000) == WAIT_OBJECT_0 &&
                             GetExitCodeProcess(child.process.hProcess, &exit) && exit == 3;
        Packet silent;
        uint64_t late = 0;
        const bool passed = handshakeCompleted && stopped && acquire(s.ready) == 2 &&
                            s.initializationError[0] != 0 && !renderAt(s.output, 1, silent, late) &&
                            silent.audio[0][0] == 0;
        std::ofstream file{std::filesystem::path(argv[2])};
        file << "{\"suite\":\"worker initialization failure\",\"count\":1,\"failed\":" << !passed
             << ",\"passed\":" << (passed ? "true" : "false") << ",\"hardwareOpened\":false}";
        return file && passed ? 0 : 1;
    }
    check("owned worker handshake in another process",
          handshakeCompleted && acquire(s.ready) == 1 && child.process.dwProcessId != GetCurrentProcessId());
    Packet input, output;
    uint64_t late = 0;
    double maximumError = 0;
    double silenceSampleError = 0, silentPeak = 0, resumedSignalPeak = 0;
    uint32_t syntheticSilentFrames = 0;
    bool transfer = true;
    for (uint64_t sequence = 1; sequence <= 24; ++sequence)
    {
        input = {};
        input.sequence = sequence;
        input.count = sequence % 3 == 0 ? 256 : sequence % 3 == 1 ? 1 : 127;
        for (uint32_t i = 0; i < input.count; ++i)
        {
            input.audio[0][i] = std::sin(static_cast<float>(sequence * 13 + i) * .17f) * .4f;
            input.audio[1][i] = -input.audio[0][i];
        }
        transfer &=
            push(s.input, input) && awaitTest([&] { return renderAt(s.output, sequence, output, late); });
        if (!transfer)
            break;
        transfer &= output.sequence == sequence && output.count == input.count;
        for (int ch = 0; ch < 2; ++ch)
            for (uint32_t i = 0; i < input.count; ++i)
                maximumError = std::max(maximumError, std::abs(static_cast<double>(output.audio[ch][i]) -
                                                               input.audio[ch][i] * .5));
    }
    check("gain samples cross real process mapping with variable frame counts",
          transfer && maximumError <= (graph ? 1e-6 : 0));
    check("no stale packets in normal transfer", late == 0);
    const auto readyAfterTransfer = acquire(s.ready);
    DWORD exitAfterTransfer = 0;
    GetExitCodeProcess(child.process.hProcess, &exitAfterTransfer);
    uint64_t nonblockingMs = 0;
    if (!graph)
    {
        input = {};
        input.count = frames;
        input.sequence = 25;
        input.flags = 1;
        check("submit hang injection",
              push(s.input, input) && awaitTest([&] { return acquire(s.active) == 1; }));
        const auto before = GetTickCount64();
        const bool duringHang = renderAt(s.output, 25, output, late);
        nonblockingMs = GetTickCount64() - before;
        check("consumer returns silence without waiting for hung worker",
              !duringHang && output.audio[0][0] == 0 && nonblockingMs < 100);
        check("worker completes late packet",
              awaitTest([&] { return acquire(s.output.write) != acquire(s.output.read); }));
        input.sequence = 26;
        input.flags = 0;
        check("submit next packet", push(s.input, input));
        check("late result discarded rather than played as current",
              awaitTest([&] { return renderAt(s.output, 26, output, late); }) && output.sequence == 26 &&
                  late == 1);
        input.sequence = 27;
        input.flags = 2;
        check("submit crash injection", push(s.input, input));
        DWORD exit = 0;
        const bool crashed = WaitForSingleObject(child.process.hProcess, 2000) == WAIT_OBJECT_0 &&
                             GetExitCodeProcess(child.process.hProcess, &exit) && exit == 86;
        check("worker crash leaves parent and mapping alive", crashed);
        check("crash produces silence, no dry fallback",
              !renderAt(s.output, 27, output, late) && output.audio[1][0] == 0);
    }
    else
    {
        input = {};
        input.sequence = 25;
        input.count = frames;
        input.flags = 1;
        check("graph worker receives protocol violation", push(s.input, input));
        DWORD exit = 0;
        check("invalid flags stop graph worker without stopping parent",
              WaitForSingleObject(child.process.hProcess, 2000) == WAIT_OBJECT_0 &&
                  GetExitCodeProcess(child.process.hProcess, &exit) && exit == 7);
        check("failed graph worker produces silence",
              !renderAt(s.output, 25, output, late) && output.audio[0][0] == 0);
    }
    InterlockedExchange(&s.stop, 1);
    auto ring = std::make_unique<Ring>();
    input = {};
    input.sequence = 1;
    input.count = frames;
    bool full = true;
    for (uint32_t i = 0; i < capacity; ++i)
        full &= push(*ring, input);
    check("bounded queue refuses overwrite when full", full && !push(*ring, input));
    input.count = frames + 1;
    check("invalid packet frames rejected", !push(*ring, input));
    Packet discarded;
    for (uint32_t i = 0; i < capacity; ++i)
        pop(*ring, discarded);
    input.count = frames;
    input.sequence = 4;
    push(*ring, input);
    check("future packet retained until its sequence",
          !renderAt(*ring, 3, output, late) && renderAt(*ring, 4, output, late) && output.sequence == 4);
    auto name2 = name + L"-restart";
    Mapping restarted;
    const bool newMap = restarted.open(name2, true);
    Child second;
    bool restart = newMap && second.start(argv[1], name2, session) &&
                   awaitTest([&] { return acquire(restarted.data->ready) == 1; });
    if (restart)
    {
        DeadlinePipeline pipeline;
        restart &= pipeline.prepare(*restarted.data,3);
        std::array<std::array<float,frames>,2> continuousIn{}, continuousOut{};
        const float* in[2]{continuousIn[0].data(),continuousIn[1].data()};
        float* out[2]{continuousOut[0].data(),continuousOut[1].data()};
        for (uint32_t n=0;n<128 && restart;++n)
        {
            for(int c=0;c<2;++c) for(uint32_t i=0;i<frames;++i) continuousIn[c][i]=float(n+c+i)/2048;
            restart &= pipeline.process(in,out);
            for(int c=0;c<2;++c) for(uint32_t i=0;i<frames;++i)
            {
                const float expected=n<3 ? 0 : float(n-3+c+i)/4096;
                restart &= std::abs(continuousOut[c][i]-expected)<1e-6f;
            }
            Sleep(10); // Synthetic harness pace, NOT 48k device scheduling proof.
        }
        check("continuous fixed-delay pipeline crosses real worker",restart && pipeline.deadlineMisses()==0);
        // Continuous source-engine silence is different from pausing IPC. This
        // synthetic clock schedule covers tone -> 2.73 s silence -> new tone in
        // the SAME worker, bridge and sequence. It is not WASAPI idle evidence.
        aura::ClockBridge bridge;
        bool continuous = restart && bridge.prepare(48000, 48000, frames, 2048, false);
        std::array<std::array<float, frames>, 2> source{};
        const float* sourceIn[]{source[0].data(), source[1].data()};
        float* bridged[]{continuousIn[0].data(), continuousIn[1].data()};
        std::array<std::array<std::array<float, frames>, 2>, 3> history{};
        for (unsigned n = 0; n < 8 && continuous; ++n) continuous &= bridge.push(sourceIn, frames);
        double error = 0, quietPeak = 0, resumedPeak = 0;
        for (uint32_t n = 0; n < 768 && continuous; ++n)
        {
            for (uint32_t i = 0; i < frames; ++i)
            {
                const bool silent = n >= 128 && n < 640;
                const float value = silent ? 0.0f : .3f * std::sin(float(n * frames + i) * (n < 640 ? .13f : .27f));
                source[0][i] = value; source[1][i] = -value;
            }
            continuous &= bridge.push(sourceIn, frames) && bridge.render(bridged, frames) && pipeline.process(in, out);
            if (n >= 3) for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < frames; ++i)
            {
                error = std::max(error, std::abs(double(continuousOut[c][i]) - history[n % 3][c][i] * .5));
                if (n >= 160 && n < 640) quietPeak = std::max(quietPeak, std::abs(double(continuousOut[c][i])));
                if (n >= 672) resumedPeak = std::max(resumedPeak, std::abs(double(continuousOut[c][i])));
            }
            history[n % 3] = continuousIn;
            // Test harness waits BETWEEN synthetic callbacks for the owned real
            // worker; production DeadlinePipeline never waits. No RT guarantee.
            // Yielding poll avoids stacking Windows timer-rounded sleeps for
            // 768 fake callbacks. Wait for the current OUTPUT publication, not
            // merely input pop (which precedes plugin work). No device pace.
            // Input/output have a strict one-packet-per-packet contract in this
            // fresh mapping. Prior callbacks can still be pending: outputBefore
            // +1 would mistake the previous result for this packet (or skip the
            // transient counter and wait forever). Target ALL submitted inputs.
            const auto targetPublication = acquire(restarted.data->input.write);
            continuous &= awaitTest([&] { return acquire(restarted.data->output.write) == targetPublication; }, 2000, 0);
        }
        const auto clock = bridge.diagnostics();
        check("same real worker sequence survives continuous source-engine silence", continuous && acquire(restarted.data->ready) == 1 && !pipeline.faulted());
        check("clock history remains continuous across synthetic source idle", continuous && clock.status == aura::ClockBridge::Status::running && clock.underruns == 0 && clock.overflows == 0);
        check("tone silence tone remains exactly delayed processed audio", continuous && error < 1e-6);
        check("long source silence does not replay previous signal", continuous && quietPeak < 1e-6);
        check("new signal resumes with graph gain after long source silence", continuous && resumedPeak > .14 && resumedPeak < .151);
        silenceSampleError = error; silentPeak = quietPeak; resumedSignalPeak = resumedPeak;
        syntheticSilentFrames = 512 * frames;
        InterlockedExchange(&restarted.data->stop, 1);
    }
    check("new mapping restart cannot replay prior epoch audio", restart);
    int failed = 0;
    std::ofstream file{std::filesystem::path(argv[2])};
    file << "{\"suite\":\"real cross-process transport prototype\",\"maxSampleError\":" << maximumError
         << ",\"graphWorker\":" << (graph ? "true" : "false")
         << ",\"syntheticSilentFrames\":" << syntheticSilentFrames << ",\"silenceSampleError\":" << silenceSampleError
         << ",\"silentPeak\":" << silentPeak << ",\"resumedSignalPeak\":" << resumedSignalPeak
         << ",\"readyAfterTransfer\":" << readyAfterTransfer << ",\"exitAfterTransfer\":" << exitAfterTransfer
         << ",\"hungConsumerCallMs\":" << nonblockingMs << ",\"count\":" << cases.size() << ",\"cases\":[";
    for (size_t i = 0; i < cases.size(); ++i)
    {
        if (i)
            file << ',';
        file << "{\"name\":\"" << cases[i].first << "\",\"passed\":" << (cases[i].second ? "true" : "false")
             << '}';
        failed += !cases[i].second;
    }
    file << "],\"failed\":" << failed << ",\"hardwareOpened\":false}";
    return file && failed == 0 ? 0 : 1;
}
