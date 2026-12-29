// Offline integration probe: only shared-memory IPC, never audio endpoints.
// Arguments: YourRack.exe session.json report.json contain|publish fault|input-nan|finite
#include "transport/WorkerProcess.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>

using namespace aura::transport;
int wmain(int argc, wchar_t** argv)
{
    if (argc != 6) return 2;
    const std::wstring expected = argv[4], stimulus = argv[5];
    if ((expected != L"contain" && expected != L"publish")
        || (stimulus != L"fault" && stimulus != L"input-nan" && stimulus != L"finite")) return 2;
    WorkerProcess worker;
    const auto snapshot = std::filesystem::path(argv[3]).parent_path() / L"stopped-session.json";
    bool launched = worker.launch(argv[1], argv[2], WorkerProcess::Kind::graph, 10000, snapshot.wstring());
    const auto await = [&](auto predicate, DWORD limit)
    {
        const auto deadline = GetTickCount64() + limit;
        do { if (predicate()) return true; Sleep(5); } while (GetTickCount64() < deadline);
        return false;
    };
    const bool ready = launched && await([&]
    { const auto phase = worker.poll().phase; return phase == WorkerProcess::Phase::ready
        || phase == WorkerProcess::Phase::failed; }, 11000)
        && worker.snapshot().phase == WorkerProcess::Phase::ready;
    HANDLE process = ready ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
        FALSE, worker.snapshot().processId) : nullptr;
    bool jobMember = false;
    const bool identity = process && worker.queryJobMembership(process, jobMember) == ERROR_SUCCESS && jobMember;
    Packet input, output;
    input.sequence = 1; input.count = frames;
    input.audio[0].fill(.125f); input.audio[1].fill(.25f);
    const bool firstSent = ready && push(worker.channel()->input, input) && SetEvent(worker.inputReadyEvent());
    const bool firstReturned = firstSent && await([&] { return pop(worker.channel()->output, output); }, 3000);
    const bool healthy = firstReturned && output.sequence == 1 && output.count == frames
        && std::all_of(output.audio[0].begin(), output.audio[0].end(), [](float x) { return x == .1875f; })
        && std::all_of(output.audio[1].begin(), output.audio[1].end(), [](float x) { return x == .375f; });
    input.sequence = 2;
    if (stimulus == L"fault") input.audio[0][frames / 2] = std::numeric_limits<float>::max();
    else if (stimulus == L"input-nan") input.audio[0][frames / 2] = std::numeric_limits<float>::quiet_NaN();
    else input.audio[0][frames / 2] = 2.f;
    const bool sent = healthy && push(worker.channel()->input, input) && SetEvent(worker.inputReadyEvent());
    bool returned = false;
    if (sent) await([&]
    {
        returned = pop(worker.channel()->output, output);
        worker.poll();
        return returned || (process && WaitForSingleObject(process, 0) == WAIT_OBJECT_0);
    }, 3000);
    bool partial = returned && output.sequence == 2 && output.count == frames;
    if (partial)
        for (uint32_t n = 0; n < frames; ++n)
            partial &= output.audio[0][n] == (n == frames / 2
                ? (stimulus == L"finite" ? 3.f : 0.f) : .1875f) && output.audio[1][n] == .375f;
    const bool exitedBeforeStop = process && WaitForSingleObject(process, 100) == WAIT_OBJECT_0;
    const bool failedBeforeStop = worker.poll().phase == WorkerProcess::Phase::failed;
    uint32_t published = ready ? acquire(worker.channel()->output.write) : 0;
    const bool stopped = worker.stop(3000);
    const auto terminal = worker.snapshot();
    const bool exited = process && WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    if (process) CloseHandle(process);
    bool receipt = false;
    for (const auto& entry : std::filesystem::directory_iterator(snapshot.parent_path()))
        receipt |= entry.path().filename().wstring().find(L"reprepare") != std::wstring::npos;
    // reserve() creates an empty file before ready. Only bytes written by
    // write() could represent a stopped-session save.
    const auto snapshotBytes = std::filesystem::exists(snapshot) ? std::filesystem::file_size(snapshot) : 0;
    const bool containment = !returned && published == 1 && exitedBeforeStop && failedBeforeStop
        && terminal.exitCodeValid && terminal.exitCode == 9 && !receipt && snapshotBytes == 0;
    const bool publication = returned && partial && published == 2 && !exitedBeforeStop && !failedBeforeStop
        && terminal.exitCodeValid && terminal.exitCode == 0;
    const bool clean = stopped && terminal.cleanupComplete && !terminal.forced && exited;
    const bool passed = healthy && identity && sent && clean && (expected == L"contain" ? containment : publication);
    std::ofstream report{std::filesystem::path(argv[3])};
    report << std::boolalpha << "{\n\"passed\":" << passed
        << ",\n\"ready\":" << ready << ",\n\"verifiedJobMember\":" << identity
        << ",\n\"healthyFirstBlock\":" << healthy << ",\n\"stimulusSent\":" << sent
        << ",\n\"secondBlockPublished\":" << returned << ",\n\"partiallySanitizedOrControlBlock\":" << partial
        << ",\n\"publishedPackets\":" << published << ",\n\"exitedBeforeStop\":" << exitedBeforeStop
        << ",\n\"failedBeforeStop\":" << failedBeforeStop << ",\n\"nativeWorkerExit\":" << terminal.exitCode
        << ",\n\"nativeExitValid\":" << terminal.exitCodeValid << ",\n\"reprepareReceipt\":" << receipt
        << ",\n\"stoppedSnapshot\":" << std::filesystem::exists(snapshot)
        << ",\n\"snapshotBytes\":" << snapshotBytes
        << ",\n\"cleanupComplete\":" << terminal.cleanupComplete << ",\n\"forced\":" << terminal.forced
        << ",\n\"originalProcessExited\":" << exited << "\n}\n";
    return report.good() && passed ? 0 : 1;
}
