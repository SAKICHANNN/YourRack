#include "IrResampler.h"
#include "SampleRates.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

namespace aura
{
bool IrResampler::supportedRate(std::uint32_t rate) noexcept
{
    return supportedAudioSampleRate(rate);
}

double IrResampler::besselI0(double x) noexcept
{
    const auto scale = x * x / 4.0;
    double term = 1.0, sum = 1.0;
    for (unsigned k = 1; k < 64; ++k)
    {
        const auto order = static_cast<double>(k);
        term *= scale / (order * order);
        sum += term;
        if (term < sum * 1.0e-17)
            break;
    }
    return sum;
}

double IrResampler::kernel(double position, double cutoff, double denominator) noexcept
{
    // The window is defined by c*u/Z, not u/ceil(Z/c). R only bounds indexing.
    const auto scaledPosition = cutoff * position;
    const auto relative = scaledPosition / static_cast<double>(zeroCrossings);
    if (std::abs(relative) > 1.0)
        return 0.0;
    const auto angle = std::numbers::pi_v<double> * scaledPosition;
    const auto sinc = angle == 0.0 ? 1.0 : std::sin(angle) / angle;
    const auto window = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - relative * relative)))
                        / denominator;
    return cutoff * sinc * window;
}

bool IrResampler::convert(const MatrixConvolver::Matrix& source,
                          std::uint32_t sourceRate, std::uint32_t destinationRate,
                          Result& result, std::string& error)
{
    error.clear();
    // Do not clear result on entry: source may refer to its matrix. All reads
    // finish before successful publication; failure is allowed to clear it.
    const auto fail = [&](const char* reason)
    {
        result = Result{};
        error = reason;
        return false;
    };

    try
    {
        if (!supportedRate(sourceRate))
            return fail("IR source rate");
        if (!supportedInternalProcessingSampleRate(destinationRate))
            return fail("IR dest rate");

        const auto length = source[0].size();
        if (length == 0)
            return fail("IR empty");
        if (length > maxIrSamples)
            return fail("IR size");
        for (const auto& path : source)
        {
            if (path.size() != length)
                return fail("IR shape");
            for (const auto sample : path)
                if (!std::isfinite(sample))
                    return fail("IR nonfinite");
        }

        Result candidate;
        candidate.sampleRate = destinationRate;
        if (sourceRate == destinationRate)
        {
            for (std::size_t path = 0; path < source.size(); ++path)
            {
                candidate.matrix[path].resize(length);
                std::memcpy(candidate.matrix[path].data(), source[path].data(),
                            length * sizeof(float));
            }
            result = std::move(candidate);
            return true;
        }

        const auto divisor = std::gcd(sourceRate, destinationRate);
        const std::uint64_t p = destinationRate / divisor;
        const std::uint64_t q = sourceRate / divisor;
        // Six source/eight destination rates and bounded source length keep
        // these products inside uint64_t (p<=1280, q<=640, radius<=587).
        // The complete output size is checked before phase/output allocation.
        // Integer ceiling/floor fixes the complete support.
        const auto radiusNumerator = std::uint64_t{zeroCrossings} * 20 * std::max(p, q);
        const auto radiusDenominator = 19 * p;
        const auto radius = (radiusNumerator + radiusDenominator - 1) / radiusDenominator;
        const auto delay = (radius * p + q - 1) / q;
        const auto outputLength = delay + (std::uint64_t{length} - 1 + radius) * p / q + 1;
        if (outputLength > maxIrSamples)
            return fail("IR output size");

        const auto cutoff = .95 * std::min(1.0, static_cast<double>(p) / static_cast<double>(q));
        const auto gain = static_cast<double>(q) / static_cast<double>(p);
        const auto denominator = besselI0(beta);
        const auto width = static_cast<std::size_t>(2 * radius + 1);
        const auto phases = static_cast<std::size_t>(p);
        std::vector<double> weights(phases * width);
        for (std::size_t phase = 0; phase < phases; ++phase)
        {
            const auto fraction = static_cast<double>(phase) / static_cast<double>(p);
            for (std::size_t tap = 0; tap < width; ++tap)
            {
                const auto offset = static_cast<std::int64_t>(tap) - static_cast<std::int64_t>(radius);
                weights[phase * width + tap] = gain * kernel(fraction - static_cast<double>(offset),
                                                          cutoff, denominator);
            }
        }

        const auto frames = static_cast<std::size_t>(outputLength);
        for (auto& path : candidate.matrix)
            path.resize(frames);
        candidate.additionalLatencySamples = static_cast<std::uint32_t>(delay);

        const auto numerator = static_cast<std::int64_t>(p);
        const auto denominatorRate = static_cast<std::int64_t>(q);
        const auto signedRadius = static_cast<std::int64_t>(radius);
        const auto finalSource = static_cast<std::int64_t>(length - 1);
        constexpr auto floatLimit = static_cast<double>(std::numeric_limits<float>::max());
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto timeNumerator = (static_cast<std::int64_t>(frame) - static_cast<std::int64_t>(delay))
                                       * denominatorRate;
            auto center = timeNumerator / numerator;
            auto remainder = timeNumerator % numerator;
            // C++ division truncates toward zero. Negative times need floor
            // and a nonnegative phase, so the left wing is not shifted a sample.
            if (remainder < 0)
            {
                --center;
                remainder += numerator;
            }
            const auto* row = weights.data() + static_cast<std::size_t>(remainder) * width;
            const auto first = std::max(std::int64_t{0}, center - signedRadius);
            const auto last = std::min(finalSource, center + signedRadius);
            std::array<double, 4> sums{};
            for (auto n = first; n <= last; ++n)
            {
                const auto weight = row[static_cast<std::size_t>(n - center + signedRadius)];
                const auto index = static_cast<std::size_t>(n);
                for (std::size_t path = 0; path < source.size(); ++path)
                    sums[path] += static_cast<double>(source[path][index]) * weight;
            }
            for (std::size_t path = 0; path < source.size(); ++path)
            {
                if (!std::isfinite(sums[path]) || sums[path] > floatLimit || sums[path] < -floatLimit)
                    return fail("IR overflow");
                candidate.matrix[path][frame] = static_cast<float>(sums[path]);
            }
        }

        // No trim, IR-level normalisation, or boundary-weight renormalisation.
        // This move occurs only after every source read and output check succeeds.
        result = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return fail("IR allocation");
    }
    catch (...)
    {
        return fail("IR conversion");
    }
}
} // namespace aura
