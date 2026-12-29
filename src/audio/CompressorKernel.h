#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace aura
{
struct CompressorSettings
{
    float thresholdDb = -18, ratio = 2, attackMs = 10, releaseMs = 150,
          kneeDb = 6, makeupDb = 0, mix = 1, detectorHighpassHz = 0;
    bool operator==(const CompressorSettings &) const = default;
};

// Stereo-linked feed-forward compression. The same gain multiplies both
// channels. Optional first-order (6 dB/oct) HPFs affect only the detector:
// independent channels are filtered before abs/max, never the programme PCM.
// Zero Hz is OFF and retains the original full-band peak detector exactly.
// Live pole and OFF/ON detector blends ramp for 20 ms without resetting either
// filter history or the reduction envelope; such edits can change compression.
// Attack/release are one-pole time constants in the positive dB-reduction
// domain: a constant target is approached by 63.2% after one time constant.
// No lookahead, added latency, automatic makeup, clipping or peak guarantee.
// One stopped owner prepares/resets/releases; one audio owner sets/processes.
// Processing performs no allocation, locks or I/O. Channel ranges must not
// partially overlap (identical left/right pointers are supported).
class CompressorKernel
{
  public:
    using Settings = CompressorSettings;
    static constexpr std::size_t stateSize = 32;
    static constexpr std::size_t extendedStateSize = 36;
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;

    static bool validRate(double) noexcept;
    static bool validSettings(const Settings &) noexcept;
    // Call after raw validation. Original controls retain the CMP1 grid;
    // detectorHighpassHz uses integer Hz, with zero meaning OFF.
    static Settings canonical(const Settings &) noexcept;
    // Static positive attenuation, before attack/release, makeup and wet mix.
    // Negative infinity denotes digital silence; other nonfinite input or
    // invalid settings returns NaN. This is not a measured transfer curve.
    static double gainReductionDb(double inputDb, const Settings &) noexcept;

    // CMP1 followed by seven IEEE binary32 little-endian target values in
    // struct order. Exact length; validation precedes canonical snapping.
    // Legacy encode requires raw detectorHighpassHz == 0; it never silently
    // loses an enabled target. CMP2 is magic + eight float targets (36 bytes).
    // Decode accepts only the matching CMP1/32 or CMP2/36 pair. CMP1 means OFF.
    // A failed encode/decode leaves the caller's output unchanged.
    static bool encodeState(const Settings &, std::array<std::uint8_t, stateSize> &) noexcept;
    static bool encodeState(const Settings &, std::array<std::uint8_t, extendedStateSize> &) noexcept;
    static bool decodeState(const void *, std::size_t, Settings &) noexcept;

    bool prepare(const Settings &, double sampleRate) noexcept;
    bool setSettings(const Settings &) noexcept;
    // Invalid input or unrepresentable output clears both complete channels,
    // returns false and retains the previous runtime envelope/ramp state.
    // Finite samples above full scale remain permitted; this is not a limiter.
    bool process(float *left, float *right, std::size_t frames) noexcept;
    void reset() noexcept;
    void release() noexcept;
    bool isPrepared() const noexcept { return prepared; }
    double lastBlockGainReductionDb() const noexcept { return blockReduction; }
    double sampleRate() const noexcept { return rate; }

  private:
    struct Ramp
    {
        double current = 1, target = 1, step = 0;
        int remaining = 0;
        void reset(double) noexcept;
        void setTarget(double, int frames) noexcept;
        double next() noexcept;
    };
    struct DetectorHighpass
    {
        double previousInput = 0, previousOutput = 0;
        double next(double input, double pole) noexcept;
    };
    Settings requested;
    Ramp makeup, wet, detectorPole, detectorMix;
    std::array<DetectorHighpass, 2> detectorFilters{};
    double rate = 0, attackPole = 0, releasePole = 0, reduction = 0, blockReduction = 0;
    double quietCeiling = 0;
    int rampLength = 1;
    bool prepared = false;
};
} // namespace aura
