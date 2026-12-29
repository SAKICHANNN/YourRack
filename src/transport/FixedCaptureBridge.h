#pragma once
#include "ClockBridge.h"
#include <memory>

namespace aura
{
// Capture owns push/repair; render owns render. Prepare/destruction require
// both callbacks stopped. This is a real two-stage converter, not a WASAPI
// installation or qualification. All budgets below use ORIGINAL input frames.
class FixedCaptureBridge
{
public:
    struct Config
    {
        uint32_t inputRate = 192000, outputRate = 44100;
        uint32_t maximumPacketFrames = 8192;
        uint32_t rawTargetFrames = 0; // Explicit total prefill budget, never raised.
        uint32_t normalizedTargetFrames = 512;
        uint32_t maximumRenderFrames = 256;
        bool driftCorrection = true;
    };
    struct Preparation
    {
        bool accepted = false;
        uint32_t firstOutputRequiredRawFrames = 0;
        uint32_t minimumRawTargetFrames = 0;
        uint32_t maximumConvertedBlockFrames = 0;
    };
    enum class Admission { accepted, unprepared, invalidData, noSpace, bufferBudget, faulted };
    struct Coordinate { uint64_t whole = 0; uint32_t remainder = 0, denominator = 1; };
    struct Observation
    {
        // Normalized grid; do not export as raw capture SourceObservation.
        ClockBridge::SourceObservation normalized;
        Coordinate rawGridBefore, rawGridAfter;
        // Grid mapping excludes the normalized fractional cursor. The ledger
        // deliberately retains it, making repair admission conservative.
    };
    FixedCaptureBridge();
    ~FixedCaptureBridge();
    FixedCaptureBridge(const FixedCaptureBridge&) = delete;
    FixedCaptureBridge& operator=(const FixedCaptureBridge&) = delete;
    Preparation prepare(const Config&);
    Admission push(const float* const packet[2], uint32_t frames) noexcept;
    Admission pushCapturePacket(const float* const packet[2], uint32_t frames, bool clean = true) noexcept;
    Admission repair(const float* const gap[2], uint32_t gapFrames,
                     const float* const packet[2], uint32_t packetFrames) noexcept;
    bool render(float* const output[2], uint32_t frames, Observation* = nullptr) noexcept;
    // Producer only, includes un-emitted fixed-stage future support. No credit
    // borrowed from normalized startup cadence; initial policy uses zero credit.
    uint64_t outstandingRawFrames() const noexcept;
    // These two cumulative counters are also producer-only, not UI snapshots.
    uint64_t acceptedRawFrames() const noexcept;
    uint64_t convertedFrames() const noexcept;
    bool faulted() const noexcept;
    // Control/render/capture read-only snapshots. ALL frame fields belong to
    // outputRate's normalized grid, not Config::inputRate. Startup seconds
    // here exclude the fixed stage's raw future prefix. Independent atomics
    // can span callbacks; this is not a coherent transaction or device delay.
    ClockBridge::Diagnostics normalizedDiagnostics() const noexcept;
    // Capture positions use ORIGINAL device frames, output clock frequency
    // retains its own units. Neither is derived from converter publications.
    void observeCaptureClock(uint64_t firstRawFrame, uint64_t qpc100ns) noexcept;
    void invalidateCaptureClock() noexcept;
    void observeRenderClock(uint64_t position, uint64_t frequency, uint64_t qpc100ns, bool accurate = true) noexcept;
    // Exact rational NOMINAL content grid, not the filter's support interval or
    // a measured device time. Integer latency is removed by the fixed stage.
    Coordinate rawGrid(uint64_t normalizedIndex) const noexcept;
private:
    struct State;
    std::unique_ptr<State> state;
    Admission admit(const float* const gap[2], uint32_t gapFrames,
                    const float* const packet[2], uint32_t frames, bool clean = true) noexcept;
};
}
