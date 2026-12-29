#pragma once
#include "SharedTransport.h"
#include <array>
#include <vector>

namespace aura::transport
{
// Single control-thread owner. No endpoint/plugin loading in this process.
// Backend callbacks MUST be stopped before stop/destruction unmaps the channel.
// A job contains owned descendants; it is not a restricted-token sandbox.
// Stop services synchronous Windows sent messages, never ordinary queued UI.
// The caller must keep this owner alive and prevent other ownership operations
// from reentering through a window procedure. Nested stop is rejected unchanged.
// Sent-message handlers must be bounded: a deadline cannot preempt a handler.
class WorkerProcess
{
public:
    enum class Phase { idle, starting, ready, failed, stopped };
    enum class Kind { graph, fixtureProbe }; // Probe is used only by offline tests.
    static constexpr size_t retainedIdentityCapacity = 32;
    struct Snapshot
    {
        Phase phase = Phase::idle;
        DWORD processId = 0, winError = 0, exitCode = 0, cleanupError = 0;
        bool exitCodeValid = false, forced = false, cleanupComplete = true;
        // These cover the exact HANDLEs retained from bounded job snapshots.
        // Transient descendants outside those snapshots are not qualified.
        DWORD retainedDescendants = 0;
        bool jobSnapshotsComplete = true, retainedProcessesExited = true;
        // First retained identities only; total may exceed this diagnostic bound.
        std::array<DWORD, retainedIdentityCapacity> retainedProcessIds{};
        DWORD retainedIdentityCount = 0;
        bool retainedIdentitiesTruncated = false;
        uint32_t latencyFrames = 0, sampleRate = 0; // Valid ready1 prepared acknowledgement only.
        HistoryKind historyKind = HistoryKind::unprepared;
        uint64_t historySamples = 0, warmupCoverageSamples = 0;
        std::string initializationError;
    };
    WorkerProcess() = default;
    ~WorkerProcess();
    WorkerProcess(const WorkerProcess&) = delete;
    WorkerProcess& operator=(const WorkerProcess&) = delete;
    bool launch(const std::wstring& absoluteExe, const std::wstring& absoluteSession,
                Kind kind = Kind::graph, DWORD startupMilliseconds = 10000,
                const std::wstring& absoluteSnapshot = {}, uint32_t sampleRate = 48000);
    Snapshot poll(); // Nonblocking control-thread observation of owned HANDLE.
    static constexpr DWORD defaultStopGrace = 1000;
    bool stop(DWORD graceMilliseconds = defaultStopGrace); // Never call from audio callback.
    // Only for the previous owner after a matching render commit and detach.
    bool retireAfterHandoff();
    Shared* channel() const noexcept { return shared; }
    // Borrowed by render pipelines. Stop only after their matching detach or join.
    HANDLE inputReadyEvent() const noexcept { return inputReady; }
    const std::wstring& mappingName() const noexcept { return name; }
    const Snapshot& snapshot() const noexcept { return info; }
    DWORD queryJobMembership(HANDLE candidate, bool& member) const noexcept;
    // Read-only PID snapshot; callers must verify an opened HANDLE's membership.
    DWORD queryJobProcessIds(DWORD* ids, DWORD identityCapacity, DWORD& count) const noexcept;
    static std::wstring uniqueLocalName(const wchar_t* prefix);
private:
    bool stopImpl(DWORD graceMilliseconds, StopReason reason);
    static constexpr size_t maximumRetainedProcesses = 4096;
    bool closeHandles(bool releaseChannel = true) noexcept;
    void cleanupFailure(DWORD error) noexcept;
    bool jobEmpty() noexcept;
    bool retainJobProcesses() noexcept;
    bool waitForOwnedProcesses(ULONGLONG deadline) noexcept;
    void captureInitializationError();
    bool fail(DWORD error) noexcept;
    std::wstring name;
    HANDLE job = nullptr, process = nullptr, mappingHandle = nullptr, inputReady = nullptr;
    struct RetainedProcess { DWORD id; HANDLE handle; };
    std::vector<RetainedProcess> descendants;
    Shared* shared = nullptr;
    bool assigned = false, initializationCaptured = false, stopping = false;
    Snapshot info;
    ULONGLONG launched = 0;
    DWORD startupLimit = 0;
    uint32_t requestedSampleRate = 0;
    PreparedContract preparedAck{};
};
}
