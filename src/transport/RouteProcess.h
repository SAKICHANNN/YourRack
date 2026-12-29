#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <juce_core/juce_core.h>
#include <windows.h>
#include <array>
#include <atomic>
#include <vector>
#include "AuthoringUiGuard.h"

namespace aura
{
// Single desktop control-thread owner; no Engine/plugin/audio construction.
// poll/requestStop never sleep or wait positively on a process. Native status
// file I/O is bounded in size, but this is not an audio-callback/real-time API.
class RouteProcess
{
public:
    enum class Phase { idle, starting, active, stopping, stopped, faulted };
    enum class StatusPolling { synchronous, backgroundWhileActive };
    static constexpr size_t retainedIdentityCapacity = 32;
    struct Snapshot
    {
        Phase phase = Phase::idle;
        DWORD processId = 0, winError = 0, exitCode = 0, cleanupError = 0;
        bool exitCodeValid = false, forced = false, cleanupComplete = true;
        bool cleanupPending = false, cleanupDeadlineExpired = false;
        juce::var routeStatus;
        juce::String reason;
        uint64_t ownerCreated = 0, statusRevision = 0;
        bool stopSignalSent = false, jobSnapshotsComplete = true, retainedProcessesExited = true;
        juce::String stopSignalError;
        DWORD retainedDescendants = 0, retainedIdentityCount = 0;
        std::array<DWORD, retainedIdentityCapacity> retainedProcessIds{};
        bool retainedIdentitiesTruncated = false;
    };
    RouteProcess() = default;
    ~RouteProcess();
    RouteProcess(const RouteProcess&) = delete;
    RouteProcess& operator=(const RouteProcess&) = delete;
    // startupMs also bounds loss/non-advancement of active status publication.
    bool launch(const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                DWORD startupMs = 12000, DWORD stopGraceMs = 5000, bool recordTransportTiming = false);
    // Prepare the worker while the exclusive route waits to open either stream.
    bool launchPrepared(const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                        DWORD startupMs = 12000, DWORD stopGraceMs = 5000);
    bool preparedStreamsReady() const noexcept;
    bool adoptPrepared(RouteProcess& successor);
    bool launchAuthoring(const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                         DWORD startupMs = 12000, DWORD stopGraceMs = 5000, bool embeddedUiGuard = false);
    void requestStop();
    bool requestGraph(const juce::File& authoredSession, uint64_t& sequence, juce::String& error,
                      bool prepareFirstEditor = false);
    // In-memory insert edits have no authored source file. Only a later
    // control thread poll can publish the independently written request.
    bool queueGraphEdit(const juce::var&, uint64_t& sequence, juce::String& error, bool prepareFirstEditor);
    enum class EditPublication { waiting, published, refused };
    bool graphEditQueued() const noexcept { return graphWrite != nullptr; }
    EditPublication publishGraphEdit(uint64_t sequence, juce::String& error);
    void discardGraphEdit() noexcept;
    bool graphWritesDrained() const noexcept
    { return !graphWriters || graphWriters->load(std::memory_order_acquire) == 0; }
    bool requestSharedOutputMode(uint64_t sequence, bool raw);
    bool requestSilentPrefill(uint64_t sequence, int frames);
    bool cancelSilentPrefill(uint64_t sequence);
    Snapshot poll(StatusPolling = StatusPolling::synchronous);
    // A caller about to start a new observation window can drop an earlier read.
    void discardPendingStatusRead() noexcept;
    const Snapshot& snapshot() const noexcept { return info; }
    // A fault may remain owned/incomplete. Keep polling; cleanupComplete is the
    // guard for closing/restarting, rather than this phase predicate alone.
    bool terminal() const noexcept { return info.phase == Phase::stopped || info.phase == Phase::faulted; }
    bool cleanlyReleased() const noexcept;
    // Read-only record access may follow an unsuccessful run. This proves
    // resource cleanup only, never successful audio or restoration authority.
    bool resourcesReleased() const noexcept;
    DWORD queryJobMembership(HANDLE candidate, bool& member) const noexcept;
private:
    enum class Kind { systemRoute, authoring };
    bool launchImpl(Kind, const juce::File& exe, const juce::File& config, const juce::File& freshStatus,
                    DWORD startupMs, DWORD stopGraceMs, bool embeddedUiGuard = false,
                    bool recordTransportTiming = false, bool deferStreams = false);
    struct RetainedProcess { DWORD id; HANDLE handle; };
    bool fault(DWORD error, const char* reason);
    void cleanupFailure(DWORD error);
    bool retainJobProcesses();
    bool barrierComplete();
    bool releasePreparedStreams();
    void closeStreamAdmission();
    bool closeHandles();
    bool consumeUiGuard();
    void beginStop(uint64_t now);
    void force(uint64_t now);
    bool validateStatus(const juce::var&, uint64_t now, bool& advanced);
    bool nextGraphSequence(uint64_t& sequence, juce::String& error) const;
    struct GraphWrite;
    std::shared_ptr<GraphWrite> graphWrite;
    // Tied to this desk, including canceled writes from a previous route.
    std::shared_ptr<std::atomic<unsigned>> graphWriters;
    struct ActiveStatusRead;
    void queueActiveStatusRead();
    juce::File executable, statusFile;
    HANDLE process = nullptr, job = nullptr, streamAdmission = nullptr;
    std::unique_ptr<AuthoringUiGuard> uiGuard;
    std::vector<RetainedProcess> descendants;
    Snapshot info;
    juce::String revisionContent;
    std::shared_ptr<const juce::MemoryBlock> admittedStatusBytes;
    std::shared_ptr<ActiveStatusRead> activeStatusRead;
    uint64_t launchedAt = 0, lastAdvancedAt = 0, stopAt = 0, forceAt = 0;
    uint64_t issuedGraph = 0, issuedSharedMode = 0, issuedSilentPrefill = 0;
    DWORD startupLimit = 12000, stopGrace = 5000;
    Kind kind = Kind::systemRoute;
    bool assigned = false, stopRequested = false, forceIssued = false, forcePending = false, sawTerminalStatus = false;
    bool streamAdmissionGranted = false;
};
}
