#pragma once

#include "ParametricEqKernel.h"
#include <array>
#include <complex>
#include <cstddef>

namespace aura
{
// A linear six-control tonal equalizer, with explicit static sample-peak
// headroom. No detector, saturation, clipping, gate, automatic level matching,
// generated room signal or added latency. One audio owner sets/processes;
// preparation/reset/release must not race that owner. No runtime allocation.
class TransparentToneKernel
{
  public:
    static constexpr std::size_t controlCount = 6, maximumFrames = 8192;
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;
    using Settings = std::array<float, controlCount>;
    struct Descriptor
    {
        const char *id, *zh, *en, *aliases, *operation;
        EqBandType type;
        float frequencyHz, q;
    };
    static const std::array<Descriptor, controlCount> &descriptors() noexcept;
    static bool validRate(double) noexcept;
    static bool validSettings(const Settings &) noexcept;
    // Validate raw settings first; snap accepted controls to the .001 grid.
    static Settings canonical(const Settings &) noexcept;
    // Negative applied dB, not a positive reduction. Neutral is exactly 0 dB.
    // Invalid designs return NaN. This includes the documented numerical guard.
    static double headroomDb(const Settings &, double sampleRate) noexcept;
    // Full target complex response INCLUDING static headroom; Hz in [0, Fs/2].
    // Frequencies are explicitly clamped to .45*Fs as in ParametricEqKernel.
    static std::complex<double> response(const Settings &, double sampleRate, double frequencyHz) noexcept;

    bool prepare(const Settings &, double sampleRate) noexcept;
    bool setSettings(const Settings &) noexcept;
    // Zero/reset histories + any input bounded by B imply an output sample
    // bound B, including convex bank transitions (see TRANSPARENT_TONE_MATH).
    // B refers to ALL past input, not just this block. This is neither a fixed
    // full-scale ceiling nor an intersample/analogue-DAC peak guarantee.
    // Invalid blocks clear BOTH complete channels and latch failure. Reset,
    // release and settings changes cannot heal it; successful prepare can.
    // Channel regions must be disjoint or identical, not partially overlapping.
    bool process(float *left, float *right, std::size_t frames) noexcept;
    void reset() noexcept;
    void release() noexcept;
    bool isPrepared() const noexcept { return prepared; }
    bool processingFailed() const noexcept { return failed; }
    double sampleRate() const noexcept { return rate; }
    const Settings &settings() const noexcept { return requested; }
    double targetHeadroomDb() const noexcept { return requestedHeadroom; }

  private:
    struct Configuration
    {
        Settings settings{};
        std::array<EqCoefficients, controlCount> coefficients{};
        double padDb = 0, gain = 1;
        bool neutral = true;
    };
    struct History { double x1 = 0, x2 = 0, y1 = 0, y2 = 0; };
    struct Bank
    {
        Configuration config;
        std::array<std::array<History, controlCount>, 2> history{};
        double tick(std::size_t channel, double input) noexcept;
    };
    static bool configure(const Settings &, double rate, Configuration &) noexcept;
    void beginFade(const Configuration &) noexcept;
    bool fail(float *, float *, std::size_t) noexcept;
    std::array<Bank, 2> banks{};
    Configuration queued;
    Settings requested{};
    double rate = 0, requestedHeadroom = 0;
    std::size_t active = 0, fadePosition = 0, fadeLength = 1;
    bool prepared = false, failed = false, fading = false, queuePending = false;
};
} // namespace aura
