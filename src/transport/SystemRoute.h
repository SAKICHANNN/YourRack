#pragma once
#include "WasapiBackend.h"
#include "WorkerProcess.h"
#include "DiagnosticDirectory.h"
#include <juce_core/juce_core.h>
#include <optional>

namespace aura
{
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
namespace test { class SystemRouteRenderedCapture; }
#endif
// Explicit user pairing, never inferred hardware equivalence. No device I/O.
juce::String asioSystemEntrySourceMode(const juce::var&) noexcept;
// Guardian MM-role identity; native inputs retain an explicit logical render bus.
juce::String asioSystemEntryLeaseMode(const juce::var&) noexcept;
bool validAsioSystemEntry(const juce::var&) noexcept;
bool sameAsioSystemEntry(const juce::var&, const juce::var&) noexcept;
// Message/control-thread owner of an actual system route. No Engine, plugin
// constructors or editors are instantiated here. WASAPI stop/join is still
// potentially unbounded; a future desktop owner must contain this router too.
class SystemRoute
{
public:
    enum class Phase { idle, validating, workerStarting, audioStarting, priming, running, draining, stopping, stopped, faulted };
    struct Configuration
    {
        WasapiBackend::Config audio;
        juce::File session;
        // 0 explicitly runs until stopped/faulted; positive values bound test runs.
        uint32_t runSeconds = 0;
        bool entryGated = false; // Staged system takeover; not a saved listening preference.
        juce::var asioSystemEntry; // Explicit typed MM pairing + ASIO tuple, echoed in receipts.
    };
    SystemRoute();
    ~SystemRoute();
    SystemRoute(const SystemRoute&) = delete;
    SystemRoute& operator=(const SystemRoute&) = delete;
    bool start(const juce::File& configuration, const juce::File& freshStatus, const juce::File& ownExecutable,
               const juce::String& streamAdmissionEventName = {});
    void poll(); // Nonblocking observations; final backend stop/join can block.
    void requestStop() noexcept { stopRequested = true; }
    bool terminal() const noexcept { return phase == Phase::stopped || phase == Phase::faulted; }
    int exitCode() const noexcept { return phase == Phase::stopped ? 0 : 1; }
    juce::var status() const;
    static juce::String parseConfiguration(const juce::var&, Configuration&);
    static bool audioIsRunning(const WasapiBackend::Diagnostics&) noexcept;
    static Phase observedAudioPhase(const WasapiBackend::Diagnostics&) noexcept;
    static bool mayStopBackend(const WasapiBackend::Diagnostics&, uint64_t nowMs, uint64_t drainStartedMs) noexcept;
    static bool mayRecoverSnapshot(const juce::String& reason, bool ran, bool backendStopped, bool validSnapshot,
        const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept;
    static bool mayReprepareSnapshot(bool backendStopped, bool completedCapture,
        const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept;
    // Cleanup opportunity only; never authorizes adoption of a stopped snapshot.
    static bool mayWaitForReprepareCleanup(const WasapiBackend::Diagnostics&,
        const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept;
    static bool mayWaitForCaptureFaultCleanup(const WasapiBackend::Diagnostics&,
        const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept;
    // The reader holds a shared byte-range lock, so it never accepts a partial
    // status rewrite. Writers exclusively lock the entire file before writing.
    static juce::var readStatus(const juce::File&, juce::String& error);
    static bool signalStop(const juce::File& status, const juce::File& ownExecutable, juce::String& error);
private:
    friend class RouteProcess;
    friend struct SystemRouteStatusTests; // Exercises actual publication without opening any stream.
    friend struct WorkerShutdownTests; // Offline finish/snapshot child integration.
    friend struct GraphRouteIntegrationTests;
    // The caller owns a shared lock on a freshly opened read handle. With
    // admittedBytes, an exact repeat returns void with no error.
    static juce::var readLockedStatus(HANDLE, juce::String& error, juce::MemoryBlock* bytes = nullptr,
                                      const juce::MemoryBlock* admittedBytes = nullptr);
    static void readLockedStatusBytes(HANDLE, juce::String& error, juce::MemoryBlock& bytes,
                                      const juce::MemoryBlock* admittedBytes);
    static juce::var decodeStatus(const juce::MemoryBlock& bytes, juce::String& error);
    int32_t validateAudioEndpoints();
    void beginDrain(int32_t error, const char* reason);
    void observeAudioSnapshot(const WasapiBackend::Diagnostics&);
    void finish();
    void pollGraph(uint64_t now);
    void syncGraphSelection();
    bool stopOtherWorker();
    void pollSharedMode(uint64_t now);
    void pollSilentPrefill(uint64_t now);
    void syncSharedModeResult() noexcept;
    bool canSwitchSharedMode() const noexcept;
    bool canAdjustSilentPrefill() const noexcept;
    int effectivePrefill() const noexcept;
    bool effectiveRawOutput() const noexcept { return appliedRawOutput.value_or(configuration.audio.rawOutput); }
    transport::WorkerProcess& activeWorker() { return activeAlternate ? alternate : worker; }
    transport::WorkerProcess& otherWorker() { return activeAlternate ? worker : alternate; }
    bool publish(bool terminalWrite = false);
    void latch(int32_t error, const char* reason);
    Phase phase = Phase::idle;
    Configuration configuration;
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
    std::unique_ptr<test::SystemRouteRenderedCapture> renderedCapture;
#endif
    transport::WorkerProcess worker; // Declared before backend: backend destroyed first.
    transport::WorkerProcess alternate;
    std::unique_ptr<WasapiBackend> backend;
    WasapiBackend::Diagnostics audio{};
    WasapiBackend::TimingTraceReport timingTrace{};
    bool timingTraceExportAttempted = false;
    transport::DiagnosticDirectory diagnosticDirectory;
    // Opt-in QPC milestones share the clock of the output lineage.
    int64_t workerLaunchQpc = 0, workerReadyQpc = 0, backendReleasedQpc = 0, workersReleasedQpc = 0;
    bool deadlineTimingExportAttempted = false;
    DWORD deadlineTimingError = ERROR_SUCCESS;
    WasapiBackend::SubmissionCadence submissionCadence{};
    WasapiBackend::InputQueueTiming inputQueueTiming{};
    transport::WorkerProcess::Snapshot process{};
    HANDLE statusHandle = INVALID_HANDLE_VALUE, stopEvent = nullptr, entryEvent = nullptr;
    HANDLE streamAdmission = nullptr; // Owned wait-only handle for an explicit cutover.
    uint64_t streamAdmissionDeadline = 0;
    std::wstring stopName, entryName;
    juce::String errorReason;
    int32_t errorCode = 0;
    WasapiBackend::UnavailableEndpoint preflightUnavailableEndpoint = WasapiBackend::UnavailableEndpoint::none;
    DWORD statusError = 0;
    uint64_t ownerCreated = 0, started = 0, audioStart = 0, drainStart = 0, published = 0, revision = 0;
    bool stopRequested = false, normalStop = false, everRunning = false, runningPublished = false, drainDeadlineExpired = false;
    bool polling = false; // Sent window messages must not reenter a control transition.
    bool backendStopCompleted = false;
    juce::File sessionSnapshot;
    bool sessionSnapshotSaved = false;
    bool sessionSnapshotRecoverable = false;
    bool sessionSnapshotReprepare = false;
    juce::File routeDirectory, ownExecutable, candidateSession, candidateSnapshot;
    bool activeAlternate = false, graphPending = false, graphOffered = false, graphCommitted = false, graphCleanupComplete = true;
    uint64_t publishedGraphResult = 0;
    uint64_t graphSequence = 0, workerGeneration = 0, graphStarted = 0, graphDeadline = 0;
    DWORD graphError = 0, graphNewPid = 0, graphRetiredPid = 0;
    std::string graphInitializationError;
    bool graphRetiredForced = false;
    juce::String graphPhase{"idle"};
    transport::GraphHandoff::Snapshot handoff{};
    uint64_t sharedModeSequence = 0, sharedModeDeadline = 0;
    int32_t sharedModeResult = E_NOTIMPL;
    std::optional<bool> appliedRawOutput;
    bool sharedModeStatusChanged = false;
    uint64_t silentPrefillSequence = 0, silentPrefillDeadline = 0;
    int silentPrefillRequested = 0;
    int32_t silentPrefillResult = E_NOTIMPL, silentPrefillCancellation = S_OK;
    bool silentPrefillStatusChanged = false;
};
}
