#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "audio/SampleRates.h"

namespace aura
{
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line separation of SPSC indices.
#endif
// SPSC contract: exactly one producer calls push; exactly one consumer calls render.
// prepare/reset/destruction require BOTH callback threads to have stopped.
// No devices, settings, I/O, mutexes or callback-time allocation are used here.
class ClockBridge
{
public:
    static constexpr int taps = 256, phases = 2048;
    static constexpr int lookaheadFrames = taps / 2;
    // Preserve both qualified old-ratio kernels. Each additional octave beyond
    // the former 96k/44.1k and 192k/44.1k bounds doubles source-grid support.
    static constexpr int filterLookaheadForRates(double inRate, double outRate) noexcept
    {
        if (!supportedAudioSampleRate(inRate) || !supportedAudioSampleRate(outRate)) return 0;
        if (inRate * 44100 > outRate * 192000) return 2 * taps;
        return inRate * 44100 > outRate * 96000 ? taps : lookaheadFrames;
    }
    enum class Status : unsigned { unprepared, priming, running, underrun, overflow, invalidCall };
    // First producer capacity rejection, using the exact tail acquired by push.
    // Plain producer-owned storage: read only on that producer thread or after
    // BOTH callback threads have stopped/joined. Not a concurrent UI snapshot.
    struct CapacityRejection
    {
        bool present = false;
        Status statusBefore = Status::unprepared;
        uint64_t capacityFrames = 0, writeHead = 0, acquiredTail = 0, usedFrames = 0, freeFrames = 0;
        uint32_t incomingFrames = 0;
        uint64_t pushedFramesBefore = 0;
    };
    // Consumer-owned optional same-call observation; never read by control/DSP.
    // Head includes the initial zero history (filterLookahead - 1). A successful
    // synthetic recovery consumes no source. Source-backed is SRC success only,
    // not proof of downstream submission/playback. At startup cursorBefore
    // is the FIR cursor after any proven zero-prefix adjustment.
    // QPC fields are caller-filled.
    struct SourceObservation
    {
        bool called = false, headAcquired = false, callSucceeded = false;
        bool sourceBacked = false, syntheticRecovery = false;
        uint32_t requestedFrames = 0;
        Status statusBefore = Status::unprepared, statusAfter = Status::unprepared;
        uint64_t acquiredHead = 0, cursorBefore = 0, cursorAfter = 0;
        double fractionBefore = 0, fractionAfter = 0;
        double correctionPpmBefore = 0, correctionPpmAfter = 0, nominalRatio = 1;
        int64_t sourceCallBeginQpc = 0, sourceCallEndQpc = 0;
        bool intentionalRetargetSilence = false;
        uint32_t retargetTrimmedInputFrames = 0, intentionalRetargetSilenceFrames = 0;
    };
    struct Diagnostics
    {
        Status status;
        double bufferedInputFrames, correctionPpm;
        uint64_t underruns, overflows, pushedFrames, renderedFrames;
        uint32_t capacityFrames, targetFrames;
        int filterLookaheadInputFrames;
        // Target already includes filter lookahead: do not add these latencies.
        double nominalStartupSeconds;
        // Generated compensation, conservatively charged before downstream
        // DSP/hardware submission. Does not prove these frames were played.
        uint64_t recoveryEpisodes = 0, insertedOutputFrames = 0;
        uint32_t recoveryBudgetOutputFrames = 0;
        bool recoveryActive = false;
        // Passive first-half-second successful-render observations. Independent
        // relaxed snapshots, not one coherent concurrent transaction.
        double startupInitialInputFrames = 0, startupMeanErrorInputFrames = 0;
        uint64_t startupObservedOutputFrames = 0;
        // Reference changes only after a guarded clean startup window. It
        // supplies repair credit; only the legacy controller also shifts its setpoint.
        double startupReferenceInputFrames = 0;
        uint32_t startupReferenceState = 0; // 0 observing, 1 accepted, 2 rejected, 3 repaired/short.
        uint32_t startupRepairReserveFrames = 0;
        uint32_t startupReferenceMode = 0; // 0 none, 1 original, 2 retained reserve, 3 experimental reserve.
        // First observed optional exclusion: bit1 offset/correction, bit2 target,
        // bit4 headroom, bit8 fill span, bit16 nonclean, bit32 packet change,
        // bit64 repair/shortage. Independent snapshots, not a transaction.
        uint32_t startupReserveExclusion = 0, startupReservePacketFrames = 0;
        uint64_t startupReserveObservedOutputFrames = 0;
        double startupReserveMeanInputFrames = 0, startupReserveMinimumInputFrames = 0;
        bool experimentalClockRateRequested = false;
        uint32_t clockRatePath = 0; // Last source commit: 0 legacy/uncommitted, 1 experimental FF, 2 PI fallback, 3 publication, 4 driver fit, 5 initial nominal collection, 6 retained driver prior; FIFO guards remain authoritative.
        uint32_t clockRateFallbackReason = 0; // 0 none, 1 clocks/reference, 2 headroom, 3 drift disabled.
        double startupReferenceDelaySeconds = 0; // Reference/inputRate; legacy setpoint shift only, not measured latency.
        // Last source-preflight commit, from the same captured readiness values.
        // Bits1 capture rate/QPC absent,2 render rate absent,4 capture incoherent,
        // 8 capture ahead,16 capture stale,32 render stale,64 relative>500ppm,
        // 128 experimental reference/default matched bin absent. Independent scalar
        // snapshots can span adjacent callbacks; they are not a transaction.
        uint32_t clockRateReadinessFailure = 0;
        // Admitted estimator rate relative to nominal, not raw driver slope.
        // Path6 retains the older admitted pair; it is not fresh chronology.
        // 0 also represents unavailable; interpret with bits1/2/4 above.
        double clockObservedCapturePpm = 0, clockObservedRenderPpm = 0;
        uint64_t idleInsertedOutputFrames = 0;
        uint32_t idleRecoveryBudgetOutputFrames = 0;
        uint64_t idleTrimmedInputFrames = 0;
        uint32_t startupTrimmedInputFrames = 0;
        uint32_t liveTargetFrames = 0;
        bool silentRetargetPending = false;
        uint64_t silentRetargetTrimmedInputFrames = 0, silentRetargetInsertedOutputFrames = 0;
    };
    // Zero-correction working-band floor for the declared output quantum.
    // Does not promise a publication-free startup burst or arbitrary jitter.
    static uint32_t minimumTrackingTarget(double inputRate, double outputRate,
                                         uint32_t outputFrames = 256) noexcept;
    // Exact product nominal rates only. The default drift controller also
    // requires its 256-frame working-band floor. Correction-disabled and
    // explicit legacy experiments retain the selected kernel's 4*lookahead floor.
    // captureDeviceRate=0 means inputRate. A preceding fixed converter can
    // supply its raw device rate for default driver fits; legacy experiments
    // cannot use this coordinate conversion.
    bool prepare(double inputRate, double outputRate, uint32_t maxInputFrames = 4096,
                 uint32_t targetFrames = 2048, bool enableDriftCorrection = true,
                 bool enableBoundedRecovery = false, bool retainStartupReserve = false,
                 bool experimentalClockRate = false, double captureDeviceRate = 0, bool enableIdleRecovery = false,
                 bool trimStartupSilence = false, bool enableSilentRetarget = false);
    // One control thread may request or cancel. The render thread owns the
    // cursor and completes a refill once its first silent quantum is committed.
    // A retarget begins only at a 256-frame render quantum with a proven zero span.
    bool requestSilentRetarget(uint32_t frames) noexcept;
    void cancelSilentRetarget() noexcept;
    uint32_t liveTargetFrames() const noexcept;
    bool silentRetargetPending() const noexcept;
    bool push(const float* const stereo[2], uint32_t frames) noexcept;
    // Producer only: conservative reservation before an irreversible upstream
    // converter call. A consumer can only release more space meanwhile.
    uint32_t writableInputFrames() const noexcept;
    // The upstream converter has already admitted a whole repair in ORIGINAL
    // source units. Never reinterpret its converted output as a raw gap.
    // Bracket the resulting single publication, even when it produces zero PCM.
    bool pushConvertedSpan(const float* const stereo[2], uint32_t frames, bool repaired) noexcept;
    // Capture producer only: one validated, clean individual capture packet.
    // Ordinary push and priming publications never establish packet cadence.
    // Opt-in reserve accepts stationary queued PCM within one stable packet or
    // 10ms, whichever is smaller. This is a delay policy, not clock calibration.
    bool pushCapturePacket(const float* const stereo[2], uint32_t frames, bool clean = true) noexcept;
    enum class CaptureRepairResult { accepted, faulted, invalidData, noSpace, bufferBudget };
    // Capture producer only. Preserve the whole known gap + packet chronology,
    // with at most one additional target plus accepted positive-startup backlog
    // credit of forward queued input. Hole size and recovery budget stay fixed. Validate both
    // spans before a single head publication. Rejection publishes nothing.
    CaptureRepairResult pushCaptureRepair(const float* const gap[2], uint32_t gapFrames,
        const float* const packet[2], uint32_t packetFrames) noexcept;
    // Priming returns false + silence without incrementing underruns. A running
    // shortage / overflow latches a fault by default. Explicit bounded recovery
    // inserts faded silence without consuming source PCM, up to one startup
    // target's output-time over this entire prepared lifetime. It is not lossless.
    bool render(float* const stereo[2], uint32_t frames, SourceObservation* observation = nullptr) noexcept;
    // Capture producer only. Read after a completed push to include its exact
    // publication, including concealed gap; this is not a concurrent snapshot.
    uint64_t publishedInputFrames() const noexcept { return pushedCount.load(std::memory_order_relaxed); }
    // Producer only, or after BOTH callback threads stopped/joined. Cleared by
    // stopped prepare(), including a refused new preparation.
    CapacityRejection capacityRejection() const noexcept { return firstCapacityRejection; }
    Diagnostics diagnostics() const noexcept;
    // Producer / consumer respectively. QPC is WASAPI 100ns, positions use
    // first capture frames and GetFrequency render units. No chronology bypass.
    void observeCaptureClock(uint64_t firstFrame, uint64_t qpc100ns) noexcept;
    void invalidateCaptureClock() noexcept;
    void observeRenderClock(uint64_t position, uint64_t frequency,
                            uint64_t qpc100ns, bool accurate = true) noexcept;
    // Consumer only, when a different render stream takes over the same PCM cursor.
    void beginRenderClockEpoch() noexcept;
private:
    bool pushInput(const float* const stereo[2], uint32_t frames, bool clean) noexcept;
    void commitSilentRetarget(uint32_t frames) noexcept;
    uint32_t serviceSilentRetarget(float* const stereo[2], uint32_t count, uint64_t head, double& available,
                                  bool clean, SourceObservation*) noexcept;
    bool renderImpl(float* const stereo[2], uint32_t frames, SourceObservation*, bool allowRetarget) noexcept;
    static constexpr uint32_t silentRetargetQuantum = 256;
    bool silentRetargetEnabled = false;
    // High 32 bits are the control-owned ticket. The low word stores the
    // target and a render-owned commit bit, so cancelling cannot undo a hold.
    uint32_t silentRetargetTicket = 0, silentRetargetRemaining = 0;
    std::atomic<uint64_t> silentRetargetCommand { 0 }, silentRetargetDirtyEnd { 0 };
    std::atomic<uint32_t> silentRetargetTarget { 0 };
    std::atomic<uint64_t> silentRetargetTrimmed { 0 }, silentRetargetInserted { 0 };
    // Each callback owns its fit. Absolute WASAPI 100ns bins make the two
    // free-intercept slopes refer to the same interval, without rounding large
    // device positions to double before subtracting their integer origins.
    struct DriverWindow
    {
        uint64_t bin = 0, originPosition = 0, firstQpc = 0, lastQpc = 0, samples = 0;
        uint64_t closedBin = 0;
        double meanX = 0, meanY = 0, m2X = 0, covXY = 0, closedRate = 0;
        bool completeBin = false, rejectedFullBin = false;
        void observe(uint64_t position, uint64_t qpc, double positionScale, double nominal, double admission) noexcept;
    };
    struct DriverPair
    {
        uint64_t captureEpoch = 0, renderEpoch = 0, bin = 0, sourceEpoch = 0;
        double captureRate = 0, renderRate = 0;
        bool valid = false;
    };
    DriverWindow captureDriverWindow, renderDriverWindow; // Producer / consumer respectively.
    // Prepared unit conversion only. Device identity remains in raw integer
    // frames; the centered slope converts differences into the input PCM grid.
    double captureDriverPositionScale = 1;
    uint64_t captureDriverEpoch = 0, captureDriverLastFrame = 0, captureDriverLastQpc = 0;
    uint64_t renderDriverEpoch = 0, renderDriverFrequency = 0, renderDriverObservedQpc = 0;
    uint64_t renderDriverLastFrame = 0, renderDriverProgressQpc = 0;
    // Source/device-coordinate identity survives timestamp-only fit resets.
    uint64_t captureSourceEpoch = 0, captureSourceLastFrame = 0; // Producer only.
    bool captureSourceHasFrame = false;
    uint64_t renderIdentityFrame = 0, renderIdentityFrequency = 0; // Consumer only.
    bool renderIdentityHasFrame = false;
    bool captureDriverHasProgress = false, renderDriverHasProgress = false; // Producer / consumer respectively.
    double renderDriverProgressAge = 0; // Successful/attempted output time since actual progress observation.
    DriverPair driverPair; // Consumer only; commits with successful source preflight.
    // Consumer only. Keep the last committed key even when revoked, so an old
    // closed pair cannot rearm. The raw rate excludes applied guard and trim.
    DriverPair retainedDriverPair;
    double retainedDriverRelative = 0, retainedDriverOutputAge = 0;
    uint64_t retainedDriverDeadlineQpc = 0, driverDeadlineAnchorQpc = 0;
    bool retainedDriverEligible = false, retainedDriverHolding = false;
    // New default payload uses sequentially consistent atomic operations for
    // sequence AND payload. One total order makes an equal even sequence around
    // the bounded read exclude any interleaved generation, including on ARM.
    std::atomic<uint64_t> driverCaptureSequence { 0 }, driverCaptureEpoch { 0 };
    std::atomic<uint64_t> driverCaptureBin { 0 }, driverCaptureProgressQpc { 0 };
    std::atomic<uint64_t> driverCaptureSourceEpoch { 0 };
    std::atomic<double> driverCaptureRate { 0 };
    std::atomic<uint32_t> driverCaptureProgressState { 0 }; // bit1 actual progress, bit2 latest complete fit rejected.
    enum class InitialAcquisition { waiting, acquiring, finished };
    InitialAcquisition initialAcquisition = InitialAcquisition::waiting; // Consumer only.
    uint64_t acquisitionCaptureEpoch = 0, acquisitionRenderEpoch = 0;
    uint64_t acquisitionFirstFullBin = 0, acquisitionDeadlineQpc = 0;
    bool selectInitialAcquisition(bool driverReady, bool coherent, uint32_t captureProgress,
        uint64_t captureQpc, uint64_t captureEpoch, uint64_t captureBin, double captureRate,
        uint32_t failures) noexcept;
    void publishDriverCapture() noexcept;
    void invalidateDriverSource() noexcept;
    void resetDriverRender() noexcept;
    void revokeDriverPrior() noexcept;
    bool selectDriverPrior(bool driverReady, bool coherent, double outputSeconds) noexcept;
    void commitDriverPrior(const DriverPair&, double relative) noexcept;
    bool driverAuthority(DriverPair&, uint32_t& failures, double& capturePpm, double& renderPpm,
                         double& relative, bool& initialNominal, bool& coherent, uint64_t& sourceEpoch) noexcept;
    // Separate synchronization for accepted source-gap repair publications.
    std::atomic<uint64_t> publicationRepairSequence { 0 };
    uint64_t publicationSeenRepairSequence = 0, publicationOriginHead = 0;
    uint64_t publicationSamples = 0, publicationFrames = 0;
    double publicationWeight = 0;
    double publicationMeanX = 0, publicationMeanY = 0, publicationM2X = 0, publicationCovXY = 0;
    double publicationEstimate = 0;
    int publicationGuardSide = 0;
    // Consumer-owned inventory control; never read concurrently by the UI.
    bool publicationInventoryInitialized = false;
    double publicationInventoryFiltered = 0;

    void resetPublicationWindow() noexcept;
    void observePublication(uint64_t head, uint32_t frames) noexcept;
    bool publicationTracking = false;
    bool experimentalClockRate = false;
    double guardFilter = 0, guardIntegral = 0;
    int guardSide = 0;
    std::atomic<uint64_t> captureClockSequence { 0 }, capturePublishedQpc { 0 };
    std::atomic<double> captureRateHz { 0 };
    uint64_t captureAnchorFrame = 0, captureAnchorQpc = 0, captureLastFrame = 0, captureLastQpc = 0;
    uint64_t renderAnchorFrame = 0, renderAnchorQpc = 0, renderLastFrame = 0, renderLastQpc = 0;
    uint64_t renderFrequency = 0, renderObservedQpc = 0;
    double renderRateHz = 0;
    std::atomic<uint32_t> clockRatePathSnapshot { 0 }, clockRateFallbackSnapshot { 0 };
    std::atomic<uint32_t> clockReadinessFailureSnapshot { 0 };
    std::atomic<double> clockCapturePpmSnapshot { 0 }, clockRenderPpmSnapshot { 0 };
    static double besselI0(double) noexcept;
    static bool fault(Status s) noexcept { return s != Status::priming && s != Status::running; }
    void silence(float* const[2], uint32_t) noexcept;
    void invalidateStartupObservation() noexcept;
    alignas(64) std::atomic<uint64_t> publishedHead { 0 };
    alignas(64) std::atomic<uint64_t> publishedTail { 0 };
    alignas(64) std::atomic<Status> status { Status::unprepared };
    std::atomic<uint64_t> underflowCount { 0 }, overflowCount { 0 }, pushedCount { 0 }, renderedCount { 0 };
    std::atomic<double> occupancySnapshot { 0 }, ppmSnapshot { 0 };
    std::atomic<double> startupInitialSnapshot { 0 }, startupMeanSnapshot { 0 };
    std::atomic<uint64_t> startupFramesSnapshot { 0 };
    uint64_t startupFrames = 0;
    double startupErrorWeighted = 0;
    bool startupReferenceDecided = false;
    double startupReference = 0, startupMinimumFill = 1e30, startupMaximumFill = -1e30;
    uint32_t startupQuantum = 0;
    // Atomic seal: high32 admission state, low32 fixed whole-frame backlog credit.
    // Producer can invalidate an observing window without reading render state.
    std::atomic<uint64_t> startupAdmission { 0 };
    std::atomic<double> startupReferenceSnapshot { 0 };
    std::atomic<uint32_t> startupReferenceModeSnapshot { 0 };
    bool retainStartupReserve = false, reserveReferenceDecided = false;
    // Separate optional seal: size mismatch must not suppress original admission.
    // Only render can seal0->1; producer repair/mismatch can invalidate0->3.
    std::atomic<uint64_t> reserveAdmission { 0 }, captureCadence { 0 };
    uint32_t capturePacketFrames = 0, capturePacketCount = 0; // producer-owned
    bool capturePacketSizeStable = true; // producer-owned
    uint64_t reserveFrames = 0;
    double reserveErrorWeighted = 0, reserveMinimumFill = 1e30, reserveMaximumFill = -1e30;
    std::atomic<uint64_t> reserveFramesSnapshot { 0 };
    std::atomic<double> reserveMeanSnapshot { 0 }, reserveMinimumSnapshot { 0 };
    std::atomic<uint64_t> recoveryCount { 0 }, programmeInsertedCount { 0 }, idleInsertedCount { 0 }, idleTrimmedCount { 0 };
    std::atomic<bool> recovering { false };
    std::vector<float> left, right;
    std::vector<double> coefficients;
    CapacityRejection firstCapacityRejection; // Producer-owned, never concurrently sampled.
    uint64_t writeHead = 0, cursor = 0;
    uint32_t capacity = 0, mask = 0, target = 0, maxPush = 0;
    uint32_t startupTrimStep = 0;
    std::atomic<uint32_t> startupTrimmedCount { 0 };
    int filterTaps = taps, filterLookahead = lookaheadFrames;
    double inputRate = 0, outputRate = 0, nominalRatio = 1, fraction = 0;
    double integral = 0, filteredError = 0, currentCorrection = 0;
    bool driftCorrection = true;
    uint32_t recoveryBudget = 0, fadeOutPosition = 64, fadeInRemaining = 0;
    uint32_t idleRecoveryBudget = 0, silenceProofFrames = 0, sourceSilentFrames = 0;
    uint32_t idleBudgetUsed = 0, resumedProgrammeFrames = 0;
    bool idleRearmBlocked = false;
    std::atomic<uint64_t> uncleanIdleInputEnd { 0 };
    uint64_t idleTrimCredit = 0; // Input frames multiplied by the nominal output rate.
    float lastInput[2] { 0, 0 };
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
}
