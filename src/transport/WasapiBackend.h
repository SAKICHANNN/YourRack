#pragma once
#include "CaptureClockBridge.h"
#include "CaptureContinuity.h"
#include "DeadlinePipeline.h"
#include "GraphHandoff.h"
#include "WasapiDucking.h"
#include "OutputSampleFormat.h"
#include "AsioReopenPolicy.h"
#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <functional>

namespace aura
{
struct SharedStreamEffects;
// Experimental independent-client transport. Construction/enumeration never starts
// endpoints. start requires an explicit system route configuration.
class WasapiBackend
{
public:
    enum class OutputBackend : uint32_t { wasapi, asio };
    enum class Phase : uint32_t { idle, starting, active, stopped, failed };
    enum class CaptureFaultStage : uint32_t
    { none, setup, wait, progressTimeout, sourceFeed, getNextPacketSize, getBuffer,
      continuityRejected, missingPayload, decode, releaseBuffer, gapFifoPush, packetFifoPush, continuityCommit, recoveryBudget };
    static constexpr const char* captureFaultName(CaptureFaultStage stage) noexcept
    {
        switch (stage)
        {
        case CaptureFaultStage::none: return "none";
        case CaptureFaultStage::setup: return "setup";
        case CaptureFaultStage::wait: return "wait";
        case CaptureFaultStage::progressTimeout: return "progress-timeout";
        case CaptureFaultStage::sourceFeed: return "source-feed";
        case CaptureFaultStage::getNextPacketSize: return "get-next-packet-size";
        case CaptureFaultStage::getBuffer: return "get-buffer";
        case CaptureFaultStage::continuityRejected: return "continuity-rejected";
        case CaptureFaultStage::missingPayload: return "missing-payload";
        case CaptureFaultStage::decode: return "decode";
        case CaptureFaultStage::releaseBuffer: return "release-buffer";
        case CaptureFaultStage::gapFifoPush: return "gap-fifo-push";
        case CaptureFaultStage::recoveryBudget: return "recovery-budget";
        case CaptureFaultStage::packetFifoPush: return "packet-fifo-push";
        case CaptureFaultStage::continuityCommit: return "continuity-commit";
        }
        return "unknown";
    }
    struct CaptureFault
    {
        CaptureFaultStage stage = CaptureFaultStage::none;
        int32_t error = 0; // First failing stage; final captureError can differ on release failure.
        transport::CaptureContinuity::RejectReason rejectReason = transport::CaptureContinuity::RejectReason::none;
        bool hasPacket = false, anchored = false, forwardGapKnown = false;
        uint64_t position = 0, expectedPosition = 0, forwardGapFrames = 0;
        uint32_t packetFrames = 0, packetFlags = 0, inputRate = 0;
        ClockBridge::Status clockStatus = ClockBridge::Status::unprepared;
        double bufferedInputFrames = 0;
    };
    struct Config
    {
        std::wstring captureId, renderId;
        OutputBackend outputBackend = OutputBackend::wasapi;
        std::wstring asioDriverId;
        uint32_t asioLeftChannel = 0, asioRightChannel = 1;
        AsioReopenGuard asioRecoveryGuard;
        std::wstring systemTargetRenderId, systemFallbackRenderId; // ASIO entry only; MM IDs, never driver IDs.
        bool loopback = false, exclusiveOutput = false;
        // Explicit eCapture only: exact stereo PCM24.
        // Never falls back to shared input or another representation.
        bool exclusiveInput = false;
        // Explicit shared multichannel to stereo conversion; never exclusive input.
        bool stereoDownmix = false;
        // Exclusive input only. False retains packed PCM24; true explicitly
        // requests 24 valid bits in a 32-bit container.
        bool inputPcm24In32 = false;
        // Exclusive eCapture only. 0 retains the legacy shared-engine mix rate;
        // otherwise one supported nominal rate, without changing Windows settings.
        uint32_t inputSampleRate = 0;
        // Exclusive input only. 0 requests the endpoint's default period;
        // 1..8192 requests this many frames. Actual alignment is reported.
        uint32_t inputPeriodFrames = 0;
        bool rawOutput = false; // Explicit shared RAW request; no fallback.
        // Loopback source only: an independent SHARED SILENT render stream on
        // captureId keeps the source engine active during external source idle.
        // Its real loopback continuity still requires Windows qualification.
        bool loopbackKeepAlive = true;
        bool integerDither = false;
        // Explicit startup delay policy; accepts bounded stationary queued PCM,
        // not calibrated clock drift. Existing startup behavior is the default.
        bool retainStartupReserve = false;
        // Separate default-off experiment; admits <=min(target,1024) additional
        // input frames and reported-device-rate FF. No calibration claim.
        bool experimentalClockRate = false;
        uint32_t outputRate = 48000, outputPeriodFrames = 256;
        uint32_t targetInputFrames = 2048, workerQuanta = 3;
        // Opt-in bounded digital timing evidence. No trace allocation/I/O in a
        // callback; 0 disables it, 1..128 records at most this many PCM seconds.
        // With worker timing enabled, also preallocates larger bounded service
        // history rings; their actual counts/capacities/truncation are exported.
        uint32_t timingTraceSeconds = 0;
        // Explicit fixed-stage high-quality downsampling; never selected by default.
        bool highQualitySrc = false;
        OutputSampleFormat outputFormat = OutputSampleFormat::automatic; // Exact representation; no bit-depth fallback.
        // Default-output entry only: borrowed route-owned permission event.
        // Exclusive WASAPI or explicitly paired ASIO capture; ASIO waits before driver open.
        HANDLE entryGate = nullptr;
        // One ASIO session supplies both directions; no MM capture/SRC client.
        bool asioCaptureInput = false;
        uint32_t asioInputLeftChannel = 0, asioInputRightChannel = 1;
    };
    struct Diagnostics
    {
        int32_t captureError, renderError;
        uint32_t inputRate, captureBufferFrames, renderBufferFrames, actualPeriodFrames;
        uint32_t outputClientRate;
        uint64_t discontinuities, timestampErrors, deadlineMisses, lateDropped;
        bool faultDrainCompleted;
        uint32_t outputContainerBits, outputValidBits;
        bool outputIsFloat, outputDither;
        uint64_t outputClippedSamples, conversionFailures;
        int32_t keepAliveError;
        uint32_t keepAliveBufferFrames;
        uint64_t keepAliveSubmittedFrames, emptyCapturePolls, captureProgressTimeouts;
        bool keepAliveRunning;
        Phase capturePhase, renderPhase;
        bool captureStarted, renderStarted, keepAliveStarted;
        uint64_t submittedDspFrames;
        int32_t externalFault;
        ClockBridge::Diagnostics clock;
        // Cumulative decoded input / successfully submitted pre-quantization
        // signal energy. Output excludes integer dither; not acoustic metering.
        double captureSignalEnergy, renderSignalEnergy;
        uint64_t captureSignalFrames, renderSignalFrames;
        uint64_t renderEncodedSignalFrames = 0;
        uint64_t captureRecoveries, captureConcealedFrames;
        // One capture-thread first-fault record. Live diagnostics and clock
        // fields use independent atomic loads, not a whole-backend snapshot.
        CaptureFault captureFault;
        uint64_t captureWaveformConcealedFrames = 0;
        bool stoppedOnActiveDeadline = false;
        uint64_t sharedWriteDeferrals = 0;
        // Immutable preparation metadata. Clock/captureFault fill uses
        // source.clockInputRate; capture positions and repair budgets remain raw.
        CaptureClockBridge::Metadata source{};
        uint64_t discontinuitiesBeforeRenderStart = 0;
        int firstCapturePacketDiscontinuity = -1; // Unknown until the first nonempty WASAPI packet.
        // One startup attempt on AURA's shared output session, independent of
        // audio health. Applied means API success, not measured Windows ducking.
        OutputDuckingResult outputDucking{};
        // Successfully submitted pre-quantization render PCM, after SRC/fades.
        // Independent diagnostic loads; not DAC/encoded-output peak or limiting.
        bool renderPeakObserved = false, renderPeakValid = false;
        double renderSamplePeak = 0, renderEstimatedPeak = 0;
        double renderLatestOverloadPeak = 0;
        // Preparation is distinct from a successfully started audio stream.
        bool capturePrepared = false, renderArmed = false;
        uint32_t inputContainerBits = 0, inputValidBits = 0;
        uint32_t inputChannels = 0, inputChannelMask = 0;
        bool inputStereoDownmix = false;
        bool inputIsFloat = false, inputExclusive = false;
        uint32_t requestedInputPeriodFrames = 0, actualInputPeriodFrames = 0;
        uint32_t requestedInputSampleRate = 0;
        // Native ASIO driver's output latency only, not SRC/IPC/PDC or end-to-end latency.
        uint32_t asioOutputLatencyFrames = 0;
        bool asioOutputLatencyKnown = false;
        uint32_t asioMinFrames = 0, asioMaxFrames = 0, asioPreferredFrames = 0;
        int32_t asioGranularity = 0, asioNativeType = -1;
        bool asioCaptureInput = false, asioInputLatencyKnown = false;
        uint32_t asioInputLatencyFrames = 0, asioInputPaddingFrames = 0;
        uint64_t asioAcceptedInputFrames = 0; // Excludes discarded initial buffer.
        uint64_t captureTestToneFrames = 0; // Input frames in windows dominated by the expected test frequency.
        uint64_t renderTestToneFrames = 0; // Submitted WASAPI PCM frames in matching windows.
        std::array<uint64_t, 2> renderTestIsolatedEnd{};
        uint64_t captureTestObservedFrames = 0, captureTestPeakFrames = 0;
        std::array<uint64_t, 2> captureTestIsolatedEnd{};
        bool renderRecentClipping = false, renderRecentEstimatedOverload = false;
        std::shared_ptr<const SharedStreamEffects> startupOutputEffects{};
        bool sharedModeReady = false, activeRawOutput = false;
        uint64_t sharedModeSequence = 0;
        int32_t sharedModeResult = 0; // HRESULT; E_PENDING while the render owner handles the request.
        uint32_t sharedModeBufferFrames = 0; // Actual capacity of the stopped alternate, when ready.
        int64_t wasapiOutputStreamLatency100ns = -1; // Current client's declared maximum. Negative means unavailable.
        // The ordinary deadline counters follow the active worker. These
        // record late work from candidate workers before they took over.
        uint64_t graphCandidateDeadlineMisses = 0, graphCandidateLateDropped = 0;
        bool silentPrefillEnabled = false;
        uint64_t sharedCaptureTimedPolls = 0, sharedCaptureTimedFrames = 0, sharedCaptureEmptyTimedPolls = 0;
    };
    WasapiBackend();
    ~WasapiBackend();
    WasapiBackend(const WasapiBackend&) = delete;
    WasapiBackend& operator=(const WasapiBackend&) = delete;
    enum class WorkerStartup { ready, preparing };
    static bool canPrepareBeforeWorker(const Config&) noexcept;
    bool start(const Config&, transport::Shared&, HANDLE inputReady = nullptr, WorkerStartup = WorkerStartup::ready);
    bool completeWorkerPreparation() noexcept;
    // Same production gate used by the native open path; injectable open for no-device checks.
    static int32_t openAsioAfterEntryPermission(HANDLE stop, HANDLE gate, std::atomic<bool>& armed,
        const std::function<int32_t()>& open, DWORD timeout = 10000);
    void stop();
    void requestFault(int32_t error) noexcept; // Render owns bounded ramp/drain.
    void requestDrain() noexcept; // Intentional stop uses the same ramp, without a fabricated fault.
    // Route control thread only. An admitted sequence receives a terminal result from the render owner.
    bool requestSharedOutputMode(uint64_t sequence, bool raw) noexcept;
    bool requestSilentPrefill(uint32_t frames) noexcept;
    void cancelSilentPrefill() noexcept;
    bool offerGraph(transport::Shared&, uint64_t request, HANDLE inputReady = nullptr) noexcept;
    void cancelGraph(DWORD error) noexcept;
    bool acknowledgeGraph() noexcept;
    transport::GraphHandoff::Snapshot graphStatus() const noexcept;
    uint64_t graphSubmittedRequest() const noexcept;
    Diagnostics diagnostics() const noexcept;
    struct TimingTraceReport
    {
        bool requested = false, saved = false;
        uint32_t flags = 0;
        DWORD error = 0;
        int32_t preparationError = 0;
        uint64_t inputFrames = 0, outputFrames = 0;
        uint64_t capturePackets = 0, renderPackets = 0, clockObservations = 0;
        bool lineageSaved = false;
        DWORD lineageError = 0; // Independent sidecar; AURATIM1 result unchanged.
    };
    // Control thread only, after stop/join. CREATE_NEW in this owned route
    // directory, fixed basename timing-trace.bin; never overwrites a report.
    // LE format v1: magic AURATIM1, u32 version/headerBytes/channels/seconds/
    // inputRate/outputRate/flags, i32 captureError/renderError/frequencyHr,
    // u64 frequency/inputFrames/outputFrames/capturePackets/renderPackets/
    // clocks/acceptedInputTotal/releasedOutputTotal/initialSilentFrames,
    // i32 preparationError, u32 reserved (128-byte header).
    // Then capture records (32 bytes): u64 pcmOffset/deviceFrame/qpc100ns,
    // u32 recordedFrames/WASAPI flags; render records (32 bytes): u64
    // pcmOffset/absoluteStreamFrame, u32 recordedFrames/submittedFrames/flags/
    // reserved; clock records (32 bytes): u64 devicePosition/qpc100ns/
    // releasedFramesSoFar, u32 kind, i32 HRESULT. Payload ends with input then
    // output interleaved stereo IEEE float32 PCM. All lengths are header counts.
    // Header flags: 1 input PCM cap, 2 output PCM cap, 4 capture-record cap,
    // 8 render-record cap, 16 clock-record cap. Render flags: 1 codec-failure
    // submitted silence, 2 initial prefill silence. Clock kinds: 0 pre-Start,
    // 1 after Start, 2 event observation, 3 drain observation, 4 before Stop.
    // Only S_OK clocks and capture packets without TIMESTAMP_ERROR have valid
    // timing; output frame/frequency conversion gives driver presentation,
    // never acoustic or application enqueue latency.
    TimingTraceReport exportTimingTrace(const std::wstring& routeDirectory) const;
    // Existing AURA_WORKER_TIMING=1 only. Post-join, bounded CREATE_NEW JSON;
    // optional diagnostic export failure never changes audio/worker health.
    DWORD exportDeadlineTiming(const std::wstring& routeDirectory, uint32_t workerPid, uint32_t alternateWorkerPid = 0) const;
    bool deadlineTimingEnabled() const noexcept; // Immutable after start; control owner only.
    struct SubmissionCadence
    {
        uint64_t intervals = 0;
        double meanMs = 0, longestMs = 0;
    };
    SubmissionCadence submissionCadence() const noexcept; // WASAPI only, after stop/join.
    struct InputQueueTiming
    {
        uint64_t observations = 0;
        double meanMs = 0, maxMs = 0;
    };
    InputQueueTiming inputQueueTiming() const noexcept; // WASAPI clock bridge, after stop/join.
    // Read-only IMMDevice/IAudioClient queries, no Initialize/Start/registration.
    static bool inspectEndpoints(const std::wstring& jsonFile);
    // Exact capture endpoint only. Initialises stopped shared clients
    // sequentially to inspect native capacity; never calls Start or reads PCM.
    static bool inspectCaptureCapacity(const std::wstring& endpoint, const std::wstring& jsonFile);
    // GetDevice/state/flow/canonical IDs and opt-in format/period queries.
    // Exclusive input/high-quality SRC can activate a stopped client;
    // never Initialize/Start here.
    enum class UnavailableEndpoint { none, input, output };
    static int32_t validateRoute(const Config&, Config& canonical, UnavailableEndpoint* unavailable = nullptr);
    // Opt-in 96/192->48, 176.4->88.2 and 192->96. Each endpoint still needs format and
    // buffer admission. A fixed converter is not proof of vendor zero-loss.
    // Only the 44.1 kHz path can use shared capture or output.
    // Output availability alone cannot authorize a capture format. Recheck the
    // pair after negotiating the real input, which may change after preflight.
    static bool highQualityOutputAvailable(uint32_t outputRate) noexcept
    { return outputRate == 44100 || outputRate == 48000 || outputRate == 88200 || outputRate == 96000; }
    static bool highQualityPairAvailable(uint32_t inputRate, uint32_t outputRate) noexcept
    {
        return (outputRate == 44100 && (inputRate == 88200 || inputRate == 96000 || inputRate == 176400 || inputRate == 192000))
            || ((inputRate == 96000 || inputRate == 192000) && outputRate == 48000)
            || (inputRate == 176400 && outputRate == 88200)
            || (inputRate == 192000 && outputRate == 96000);
    }
    // Input frames covering whole output quanta, drift margin and filter history,
    // including the ClockBridge minimum target; actual buffer can exceed request.
    static uint32_t requiredPrefill(uint32_t maximumOutputFrames, uint32_t inputRate, uint32_t outputRate,
        bool highQualitySrc = false) noexcept;
    static uint32_t faultDrainFrames(uint32_t endpointFrames) noexcept;
private:
#if defined(AURA_OUTPUT_LINEAGE_NATIVE_FIXTURE)
    friend struct OutputLineageNativeProbe;
#endif
    friend struct GraphRouteIntegrationTests;
    // Private offline harness entry points: same render policy/ownership,
    // synthetic PCM and simulated submission, never activate an endpoint.
    bool prepareSyntheticGraph(const Config&, transport::Shared&);
    bool syntheticGraphQuantum(const float* const input[2], float* const output[2], uint64_t& outputRequest, float* const rawOutput[2] = nullptr);
    void syntheticGraphSubmission(uint64_t request, bool succeeded);
    void captureMain();
    void renderMain();
    void renderAsioMain();
    struct State;
    std::unique_ptr<State> state;
};
}
