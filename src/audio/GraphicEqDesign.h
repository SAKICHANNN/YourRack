#pragma once

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <string>
#include <vector>

namespace aura
{
struct GraphicEqPoint
{
    double frequencyHz = 0, gainDb = 0;
    bool operator==(const GraphicEqPoint&) const = default;
};
struct GraphicEqCurve
{
    std::vector<GraphicEqPoint> points;
    double preampDb = 0;
    bool operator==(const GraphicEqCurve&) const = default;
};

// Offline design only. This preserves a bounded GraphicEQ curve's log-frequency
// / dB meaning, not Equalizer APO's complete script, finite kernel or latency.
// Never called from an audio callback. No normalization or fitted biquads.
class GraphicEqDesign final
{
public:
    enum class PhaseMode : std::uint32_t { minimumPhase = 0, linearPhase = 1, shortLinearPhase = 2 };
    static constexpr bool isLinearPhase(PhaseMode phase) noexcept
    { return phase == PhaseMode::linearPhase || phase == PhaseMode::shortLinearPhase; }
    static constexpr bool validPhase(PhaseMode phase) noexcept
    { return phase == PhaseMode::minimumPhase || isLinearPhase(phase); }
    static constexpr const char* phaseKey(PhaseMode phase) noexcept
    { return phase == PhaseMode::shortLinearPhase ? "linear-short" : isLinearPhase(phase) ? "linear" : "minimum"; }
    static constexpr std::size_t maxPoints = 1024;
    static constexpr std::size_t maxTaps = 131072;
    static constexpr double maximumErrorDb = 0.10;
    struct Result
    {
        std::vector<float> impulse;
        std::uint32_t sampleRate = 0;
        std::size_t tapCount = 0, attempts = 0;
        PhaseMode phaseMode = PhaseMode::minimumPhase;
        // Integer delay of the symmetric Type I FIR; zero for minimum phase.
        std::size_t groupDelaySamples = 0;
        bool qualityAccepted = false;
        // Actual finite FIR versus the target at sampled FFT bins. Normally
        // 20..20000 Hz; the alternate short window checks DC through Nyquist.
        double maximumGridErrorDb = 0, worstGridErrorHz = 0, maximumGridGainDb = 0;
        double maximumCriticalErrorDb = 0, worstCriticalErrorHz = 0;
        double maximumErrorDb = 0, worstErrorHz = 0;
    };
    // Strictly increasing 20..20000 Hz, gains -100..24 dB, preamp -24..0 dB.
    static bool validate(const GraphicEqCurve&, std::string& error);
    // Includes the file preamp; holds endpoint gains at DC and above the last
    // point. Invalid curve/frequency returns NaN. No allocation or mutation.
    static double targetDb(const GraphicEqCurve&, double frequencyHz) noexcept;
    // Initial power-of-two design budget (minimum-phase tap count); a linear
    // candidate uses one fewer tap. Eight existing internal rates only. Scales
    // by rate family for similar time support/resolution. Zero = bad rate.
    static std::size_t tapCount(std::uint32_t sampleRate, PhaseMode = PhaseMode::minimumPhase) noexcept;
    static std::size_t maximumBudgetMultiplier(PhaseMode phase) noexcept
    { return maxTaps / tapCount(48000, phase); } // Called only for a validated phase.
    // Minimum phase: NFFT=2*N, Hermitian log magnitude, causal real cepstrum,
    // one-sided cosine taper. Linear phase: inverse real magnitude, centred
    // symmetric cosine taper, N-1 taps and integer (N-2)/2 group delay. The
    // short variant can retry the same length with a flat-centred Tukey window
    // and an 8*N FFT to check signed response from DC through Nyquist. Starting
    // at tapCount(rate), double N up to maxTaps until the actual
    // float FIR meets 0.10 dB at grid bins AND every node/log midpoint. This is
    // not a continuous error certificate. Preamp scales exactly once.
    // Cancellation is optional for callers preparing a preview in the background.
    // Failure leaves no playable impulse; a fidelity refusal retains the latest
    // candidate's rate/N/error diagnostics. No input edits or alternate old kernel.
    static bool design(const GraphicEqCurve&, std::uint32_t sampleRate,
                       Result&, std::string& error, PhaseMode = PhaseMode::minimumPhase,
                       const std::atomic<bool>* cancel = nullptr);
    // Background live-design work: retain a prepared tap count and phase. The
    // same fidelity admission applies, but no length growth is permitted. A
    // refusal supplies no playable coefficients. Cancellation is optional and
    // observed during FFT stages and critical-point inspection.
    static bool designFixed(const GraphicEqCurve&, std::uint32_t sampleRate,
                            std::size_t preparedTaps, Result&, std::string& error,
                            PhaseMode, const std::atomic<bool>* cancel = nullptr);
private:
    static bool designInternal(const GraphicEqCurve&, std::uint32_t, Result&, std::string&,
                               PhaseMode, std::size_t fixedTaps, const std::atomic<bool>*);
};
}
