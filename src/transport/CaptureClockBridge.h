#pragma once
#include "ClockBridge.h"
#include <memory>

namespace aura
{
// Actual source adapter. Exactly one capture producer and one render consumer;
// stopped callbacks required for prepare/destruction. Default is the original
// ClockBridge. Fixed conversion is explicitly requested and never a fallback:
// raw88.2/96/176.4/192k inputs into normalized44.1/48k output domains only.
class CaptureClockBridge
{
public:
    enum class PreparationFailure { none, unsupportedFormat, bufferBudget };
    struct Metadata
    {
        bool fixedSrcActive = false;
        uint32_t rawInputRate = 0, clockInputRate = 0;
        // Required budget for the selected normalized target, not the global
        // minimum across all possible targets or endpoint bursts.
        uint32_t firstOutputRequiredRawFrames = 0, requiredRawTargetFrames = 0;
        uint32_t readyPrefixRawFrames = 0, rawPacketReserveFrames = 0;
        uint32_t normalizedTargetFrames = 0;
        // Conservative converted-ring equivalent storage in raw frames. Does
        // NOT borrow the fixed stage's internal pending PCM as extra capacity.
        uint32_t rawCapacityFrames = 0;
        // Secondary ClockBridge lookahead only, in raw-equivalent units. Fixed
        // future support is separate and already charged inside rawTarget.
        uint32_t rawFilterLookaheadFrames = 0;
    };
    CaptureClockBridge();
    ~CaptureClockBridge();
    CaptureClockBridge(const CaptureClockBridge&) = delete;
    CaptureClockBridge& operator=(const CaptureClockBridge&) = delete;
    bool prepare(double inputRate, double outputRate, uint32_t maximumInputFrames = 4096,
        uint32_t rawTargetFrames = 2048, bool driftCorrection = true,
        bool boundedRecovery = false, bool retainStartupReserve = false,
        bool experimentalClockRate = false, bool highQualitySrc = false, bool idleRecovery = false,
        bool trimStartupSilence = false, bool enableSilentRetarget = false);
    bool requestSilentRetarget(uint32_t frames) noexcept;
    void cancelSilentRetarget() noexcept;
    bool push(const float* const[2], uint32_t) noexcept;
    bool pushCapturePacket(const float* const[2], uint32_t, bool clean = true) noexcept;
    ClockBridge::CaptureRepairResult pushCaptureRepair(const float* const[2], uint32_t,
        const float* const[2], uint32_t) noexcept;
    // Observation and diagnostics always use metadata.clockInputRate. In fixed
    // mode these are normalized content-grid coordinates, never raw timestamps.
    bool render(float* const[2], uint32_t, ClockBridge::SourceObservation* = nullptr) noexcept;
    ClockBridge::Diagnostics diagnostics() const noexcept;
    // Producer only, or after BOTH callback threads stopped/joined. Standard
    // mode returns the actual raw-input ClockBridge decision. Fixed mode's
    // inner clock uses normalized frames and is not exposed here: return absent,
    // never reconstruct its tuple from a raw-budget/preflight refusal.
    ClockBridge::CapacityRejection capacityRejection() const noexcept;
    uint64_t publishedInputFrames() const noexcept; // Producer only; clock units.
    const Metadata& metadata() const noexcept { return source; } // Immutable after prepare.
    PreparationFailure preparationFailure() const noexcept { return failure; } // Setup thread only.
    bool supportsOutputBurst(uint32_t maximumOutputFrames) const noexcept;
    // Control/setup only. Minimum raw budget for production's8192-frame
    // maximum capture packet and this complete output burst, including reserve.
    static uint32_t requiredFixedPrefill(uint32_t inputRate, uint32_t outputRate,
        uint32_t maximumOutputFrames) noexcept;
    void observeCaptureClock(uint64_t, uint64_t) noexcept;
    void invalidateCaptureClock() noexcept;
    void observeRenderClock(uint64_t, uint64_t, uint64_t, bool accurate = true) noexcept;
    void beginRenderClockEpoch() noexcept;
private:
    struct State;
    std::unique_ptr<State> state;
    Metadata source;
    PreparationFailure failure = PreparationFailure::none;
};
}
