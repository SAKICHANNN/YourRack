#pragma once

#include "MatrixConvolver.h"
#include <cstdint>
#include <string>

namespace aura
{
// Offline conversion of finite, output-first LL/LR/RL/RR impulse responses.
// This is not a streaming or callback resampler. The caller retains the original
// rate/coefficients as asset identity; converted coefficients are derived data.
class IrResampler
{
public:
    static constexpr unsigned zeroCrossings = 128;
    static constexpr double beta = 12.0;
    static constexpr std::size_t maxIrSamples = MatrixConvolver::maxIrSamples;

    struct Result
    {
        MatrixConvolver::Matrix matrix;
        std::uint32_t sampleRate = 0;
        std::uint32_t additionalLatencySamples = 0;
    };

    // Source rates use SampleRates.h's eight nominal device/asset rates;
    // destinations use its internal processing rates, with the same 384 kHz
    // ceiling. Original high-rate assets retain their own identity. Same-rate
    // conversion preserves every float bit and adds no latency. Cross-rate conversion preserves both
    // wings of the centered filter, including pre-ringing, by adding integer D.
    // A future processor reports MatrixConvolver::latencySamples + D for PDC;
    // original IR propagation delays must not be added to that compensation.
    //
    // All paths must be equally long, nonempty, finite, and <= maxIrSamples.
    // Oversized complete output is rejected, never truncated or normalised.
    // Success publishes only a fully built result; source may be result.matrix.
    // Failure clears result and returns a fresh, short diagnostic in error.
    static bool convert(const MatrixConvolver::Matrix& source,
                        std::uint32_t sourceRate, std::uint32_t destinationRate,
                        Result& result, std::string& error);

private:
    static bool supportedRate(std::uint32_t) noexcept;
    static double besselI0(double) noexcept;
    static double kernel(double position, double cutoff, double denominator) noexcept;
};
} // namespace aura
