#include "MatrixConvolver.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cmath>
#include <limits>
#include <numbers>

#if (defined(_M_X64) && !defined(_M_ARM64EC)) || defined(__SSE2__)
#include <emmintrin.h>
#define AURA_MATRIX_SSE2 1
#endif

namespace aura
{
bool MatrixConvolver::prepare(const Matrix& matrix)
{ return prepareInternal(matrix, false); }

bool MatrixConvolver::prepareLive(const Matrix& matrix)
{ return prepareInternal(matrix, true); }

bool MatrixConvolver::prepareInternal(const Matrix& matrix, bool live)
{
    // An unsuccessful replacement must not leave a runnable previous kernel.
    release();

    if (!compileKernel(matrix, ownedKernel)) return false;
    try
    {
        irSamples = ownedKernel.irSamples;
        partitions = ownedKernel.partitions;
        historyPartitions = partitions + (live ? 1 : 0);
        for (auto& source : inputSpectra) source.resize(historyPartitions * fftSize);
        if (live) transitionScratch = std::make_unique<TransitionScratch>();
        currentKernel = &ownedKernel;
        transitionsEnabled = live;
        reset(); ready = true; return true;
    }
    catch (...) { release(); return false; }
}

bool MatrixConvolver::prepareKernel(const Matrix& matrix, PreparedKernel& destination)
{
    MatrixConvolver compiler;
    return compiler.compileKernel(matrix, destination);
}

bool MatrixConvolver::compileKernel(const Matrix& matrix, PreparedKernel& destination)
{
    destination.release();

    const auto length = matrix[0].size();
    if (length == 0 || length > maxIrSamples)
        return false;

    // Validate the entire source before allocating or transforming any path.
    for (const auto& path : matrix)
    {
        if (path.size() != length)
            return false;
        for (const auto sample : path)
            if (!std::isfinite(sample))
                return false;
    }

    try
    {
        const auto kernelPartitions = 1 + (length - 1) / partition;
        buildFftTables();
        auto& irSpectra = destination.irSpectra;
        auto& activePartitions = destination.activePartitions;

        const auto nonzero = [](float tap)
        { return (std::bit_cast<std::uint32_t>(tap) & 0x7fffffffu) != 0; };
        destination.diagonal = std::none_of(matrix[1].begin(), matrix[1].end(), nonzero)
            && std::none_of(matrix[2].begin(), matrix[2].end(), nonzero);

        // Only exact signed zeros may be omitted. Bit inspection retains tiny
        // nonzero taps even if the preparation thread has DAZ/FTZ enabled.
        static_assert(sizeof(float) == sizeof(std::uint32_t) && std::numeric_limits<float>::is_iec559);
        activePartitions.reserve(kernelPartitions);
        for (std::size_t p = 0; p < kernelPartitions; ++p)
        {
            const auto first = p * partition;
            const auto count = std::min(partition, length - first);
            const bool active = std::any_of(matrix.begin(), matrix.end(), [&](const auto& path)
            {
                return std::any_of(path.begin() + first, path.begin() + first + count, nonzero);
            });
            if (active) activePartitions.push_back(p);
        }

        for (std::size_t path = 0; path < irSpectra.size(); ++path)
        {
            if (destination.diagonal && (path == 1 || path == 2)) continue;
            auto& spectra = irSpectra[path];
            spectra.resize(activePartitions.size() * fftSize);
            for (std::size_t index = 0; index < activePartitions.size(); ++index)
            {
                const auto first = activePartitions[index] * partition;
                const auto count = std::min(partition, length - first);
                if (std::none_of(matrix[path].begin() + first, matrix[path].begin() + first + count, nonzero)) continue;
                work[0].fill(Complex{});
                for (std::size_t i = 0; i < count; ++i)
                    work[0][i] = Complex{static_cast<double>(matrix[path][first + i]), 0.0};
                transform(work[0], false);
                std::copy(work[0].begin(), work[0].end(), spectra.data() + index * fftSize);
            }
        }

        destination.irSamples = length;
        destination.partitions = kernelPartitions;
        return true;
    }
    catch (...)
    {
        // Allocation failures and any other preparation exception fail closed.
        // release() is non-real-time and frees even partially built resources.
        destination.release();
        return false;
    }
}

void MatrixConvolver::PreparedKernel::release() noexcept
{
    irSamples = partitions = 0; diagonal = false;
    std::vector<std::size_t>{}.swap(activePartitions);
    for (auto& path : irSpectra) std::vector<std::complex<double>>{}.swap(path);
}

bool MatrixConvolver::beginTransition(const PreparedKernel& target, std::size_t frames) noexcept
{
    if (!ready || !transitionsEnabled || !transitionScratch || transitionPending() || !frames
        || !target.isPrepared() || target.irSamples != irSamples || target.partitions != partitions
        || &target == currentKernel) return false;
    pendingKernel = &target; fadeLength = frames; fadePosition = 0;
    return true;
}

void MatrixConvolver::release() noexcept
{
    ready = false;
    transitionsEnabled = false;
    currentKernel = pendingKernel = fadingKernel = nullptr;
    irSamples = partitions = historyPartitions = 0;
    ownedKernel.release();
    transitionScratch.reset();
    for (auto& source : inputSpectra)
        std::vector<Complex>{}.swap(source);
    reset();
}

void MatrixConvolver::reset() noexcept
{
    // No capacity changes, allocation, or deallocation: immutable IR spectra
    // survive reset, while all signal history becomes the startup zero state.
    for (auto& source : inputSpectra)
        std::fill(source.begin(), source.end(), Complex{});
    for (auto& spectrum : work)
        spectrum.fill(Complex{});
    for (auto& block : inputBlock)
        block.fill(0.0);
    for (auto& block : outputBlock)
        block.fill(0.0);
    for (auto& block : overlap)
        block.fill(0.0);
    if (transitionScratch)
    {
        for (auto& block : transitionScratch->output) block.fill(0.0);
        for (auto& block : transitionScratch->overlap) block.fill(0.0);
    }
    pendingKernel = fadingKernel = nullptr;
    fadeLength = fadePosition = 0;
    phase = historyWrite = 0;
}

void MatrixConvolver::buildFftTables() noexcept
{
    static_assert(fftSize == (std::size_t{1} << fftOrder));
    for (std::size_t i = 0; i < fftSize; ++i)
    {
        auto value = i;
        std::size_t result = 0;
        for (unsigned bit = 0; bit < fftOrder; ++bit)
        {
            result = (result << 1) | (value & 1);
            value >>= 1;
        }
        reversed[i] = result;
    }
    for (std::size_t i = 0; i < twiddles.size(); ++i)
    {
        const auto angle = -2.0 * std::numbers::pi_v<double>
                           * static_cast<double>(i) / static_cast<double>(fftSize);
        twiddles[i] = Complex{std::cos(angle), std::sin(angle)};
    }
}

void MatrixConvolver::transform(Spectrum& spectrum, bool inverse) const noexcept
{
    for (std::size_t i = 0; i < fftSize; ++i)
        if (reversed[i] > i)
            std::swap(spectrum[i], spectrum[reversed[i]]);

    for (std::size_t length = 2; length <= fftSize; length <<= 1)
    {
        const auto half = length / 2;
        const auto stride = fftSize / length;
        for (std::size_t first = 0; first < fftSize; first += length)
        {
            for (std::size_t i = 0; i < half; ++i)
            {
                const auto coefficient = inverse ? std::conj(twiddles[i * stride])
                                                 : twiddles[i * stride];
                const auto even = spectrum[first + i];
                const auto odd = spectrum[first + i + half] * coefficient;
                spectrum[first + i] = even + odd;
                spectrum[first + i + half] = even - odd;
            }
        }
    }

    if (inverse)
        for (auto& bin : spectrum)
            bin /= static_cast<double>(fftSize);
}

void MatrixConvolver::processPartition() noexcept
{
    const auto writeOffset = historyWrite * fftSize;
    for (std::size_t source = 0; source < inputSpectra.size(); ++source)
    {
        work[source].fill(Complex{});
        for (std::size_t i = 0; i < partition; ++i)
            work[source][i] = Complex{inputBlock[source][i], 0.0};
        transform(work[source], false);
        std::copy(work[source].begin(), work[source].end(),
                  inputSpectra[source].data() + writeOffset);
    }

    renderKernel(*currentKernel, outputBlock, overlap);
    if (pendingKernel)
    {
        auto& targetOverlap = transitionScratch->overlap;
        // A new kernel's current lower half needs its OWN previous upper half.
        // The extra retained input partition makes every previous sum available,
        // including the oldest input of the final IR partition after ring wrap.
        fadingKernel = pendingKernel; pendingKernel = nullptr;
        accumulate(*fadingKernel, historyWrite == 0 ? historyPartitions - 1 : historyWrite - 1);
        for (std::size_t output = 0; output < work.size(); ++output)
        {
            transform(work[output], true);
            for (std::size_t i = 0; i < partition; ++i)
                targetOverlap[output][i] = work[output][i + partition].real();
        }
    }
    if (fadingKernel) renderKernel(*fadingKernel, transitionScratch->output, transitionScratch->overlap);
    if (++historyWrite == historyPartitions) historyWrite = 0;
}

void MatrixConvolver::accumulate(const PreparedKernel& kernel, std::size_t newest) noexcept
{
    const auto& irSpectra = kernel.irSpectra;
    const auto& activePartitions = kernel.activePartitions;
    const auto diagonal = kernel.diagonal;

    work[0].fill(Complex{});
    work[1].fill(Complex{});
    if (diagonal)
    {
        for (std::size_t index = 0; index < activePartitions.size(); ++index)
        {
            const auto p = activePartitions[index];
            const auto history = newest >= p ? newest - p : historyPartitions - (p - newest);
            const auto irOffset = index * fftSize;
            const auto inputOffset = history * fftSize;
#if defined(AURA_MATRIX_SSE2)
            // std::complex<double> permits array-oriented access as adjacent
            // real/imaginary doubles. SSE2 is baseline on x64; other targets
            // retain the scalar implementation below. No FMA/reassociation:
            // (ar*xr - ai*xi, ar*xi + ai*xr), then the original running sum.
            // All values are finite: bounded float inputs/taps and 512-point
            // FFTs/products remain many orders below double overflow.
            const auto multiply = [](__m128d a, __m128d b) noexcept
            {
                const auto realProduct = _mm_mul_pd(_mm_unpacklo_pd(a, a), b);
                const auto imagProduct = _mm_mul_pd(_mm_unpackhi_pd(a, a), _mm_shuffle_pd(b, b, 1));
                // Negation is exact (including signed zero); low lane subtracts,
                // high lane adds, with the same rounding as separate scalars.
                return _mm_add_pd(realProduct, _mm_xor_pd(imagProduct, _mm_set_pd(0.0, -0.0)));
            };
            const auto* leftIr = reinterpret_cast<const double*>(irSpectra[0].data() + irOffset);
            const auto* rightIr = reinterpret_cast<const double*>(irSpectra[3].data() + irOffset);
            const auto* leftInput = reinterpret_cast<const double*>(inputSpectra[0].data() + inputOffset);
            const auto* rightInput = reinterpret_cast<const double*>(inputSpectra[1].data() + inputOffset);
            auto* leftSum = reinterpret_cast<double*>(work[0].data());
            auto* rightSum = reinterpret_cast<double*>(work[1].data());
            for (std::size_t bin = 0; bin < fftSize * 2; bin += 2)
            {
                _mm_storeu_pd(leftSum + bin, _mm_add_pd(_mm_loadu_pd(leftSum + bin),
                    multiply(_mm_loadu_pd(leftIr + bin), _mm_loadu_pd(leftInput + bin))));
                _mm_storeu_pd(rightSum + bin, _mm_add_pd(_mm_loadu_pd(rightSum + bin),
                    multiply(_mm_loadu_pd(rightIr + bin), _mm_loadu_pd(rightInput + bin))));
            }
#else
            for (std::size_t bin = 0; bin < fftSize; ++bin)
            {
                work[0][bin] += irSpectra[0][irOffset + bin] * inputSpectra[0][inputOffset + bin];
                work[1][bin] += irSpectra[3][irOffset + bin] * inputSpectra[1][inputOffset + bin];
            }
#endif
        }
    }
    else if (activePartitions.size() == partitions)
    {
        // Keep the original dense loop and its arithmetic verbatim. The sparse
        // branch below repeats this small hot body to avoid changing dense codegen.
        auto history = newest;
        for (std::size_t p = 0; p < partitions; ++p)
        {
            // At block m, IR partition p multiplies input block m-p. Before the
            // history ring first wraps, its older entries are explicit zero spectra.
            const auto irOffset = p * fftSize;
            const auto inputOffset = history * fftSize;
            for (std::size_t bin = 0; bin < fftSize; ++bin)
            {
                const auto left = inputSpectra[0][inputOffset + bin];
                const auto right = inputSpectra[1][inputOffset + bin];
                work[0][bin] += irSpectra[0][irOffset + bin] * left
                                + irSpectra[1][irOffset + bin] * right;
                work[1][bin] += irSpectra[2][irOffset + bin] * left
                                + irSpectra[3][irOffset + bin] * right;
            }
            history = history == 0 ? historyPartitions - 1 : history - 1;
        }
    }
    else
    {
        for (std::size_t index = 0; index < activePartitions.size(); ++index)
        {
            const auto p = activePartitions[index];
            const auto history = newest >= p ? newest - p : historyPartitions - (p - newest);
            // At block m, IR partition p multiplies input block m-p. Before the
            // history ring first wraps, its older entries are explicit zero spectra.
            const auto irOffset = index * fftSize;
            const auto inputOffset = history * fftSize;
            for (std::size_t bin = 0; bin < fftSize; ++bin)
            {
                const auto left = inputSpectra[0][inputOffset + bin];
                const auto right = inputSpectra[1][inputOffset + bin];
                work[0][bin] += irSpectra[0][irOffset + bin] * left
                                + irSpectra[1][irOffset + bin] * right;
                work[1][bin] += irSpectra[2][irOffset + bin] * left
                                + irSpectra[3][irOffset + bin] * right;
            }
        }
    }

}

void MatrixConvolver::renderKernel(const PreparedKernel& kernel, std::array<Samples, 2>& outputSamples,
                                   std::array<Samples, 2>& tail) noexcept
{
    accumulate(kernel, historyWrite);
    for (std::size_t output = 0; output < work.size(); ++output)
    {
        transform(work[output], true);
        for (std::size_t i = 0; i < partition; ++i)
        {
            // Each 512-sample circular result is a linear convolution of two
            // zero-padded 256-sample blocks. Its upper half overlaps only the
            // next output block, after frequency-domain partition summation.
            outputSamples[output][i] = work[output][i].real() + tail[output][i];
            tail[output][i] = work[output][i + partition].real();
        }
    }
}

float MatrixConvolver::representableOutput(double value) noexcept
{
    constexpr auto limit = static_cast<double>(std::numeric_limits<float>::max());
    if (!std::isfinite(value) || value > limit || value < -limit)
        return 0.0f;
    return static_cast<float>(value);
}

void MatrixConvolver::process(const float* left, const float* right,
                             float* outLeft, float* outRight, std::size_t frames) noexcept
{
    if (!ready)
    {
        std::fill_n(outLeft, frames, 0.0f);
        std::fill_n(outRight, frames, 0.0f);
        return;
    }

    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        // Read both sides before writing either side, including in-place use.
        const auto inputLeft = left[frame];
        const auto inputRight = right[frame];
        const auto firstLeft = representableOutput(outputBlock[0][phase]);
        const auto firstRight = representableOutput(outputBlock[1][phase]);
        if (fadingKernel)
        {
            const auto& targetOutputBlock = transitionScratch->output;
            const double weight = double(fadePosition + 1) / double(fadeLength);
            const auto secondLeft = representableOutput(targetOutputBlock[0][phase]);
            const auto secondRight = representableOutput(targetOutputBlock[1][phase]);
            outLeft[frame] = representableOutput((1.0 - weight) * double(firstLeft) + weight * double(secondLeft));
            outRight[frame] = representableOutput((1.0 - weight) * double(firstRight) + weight * double(secondRight));
            if (++fadePosition == fadeLength)
            {
                currentKernel = fadingKernel; fadingKernel = nullptr;
                outputBlock = targetOutputBlock; overlap = transitionScratch->overlap;
                fadeLength = fadePosition = 0;
            }
        }
        else { outLeft[frame] = firstLeft; outRight[frame] = firstRight; }
        inputBlock[0][phase] = std::isfinite(inputLeft) ? static_cast<double>(inputLeft) : 0.0;
        inputBlock[1][phase] = std::isfinite(inputRight) ? static_cast<double>(inputRight) : 0.0;

        // Consume the old output before collecting this frame. The first P
        // outputs are zero; processing input P-1 creates output for frame P.
        // This fixes latency at P regardless of external callback boundaries.
        if (++phase == partition)
        {
            processPartition();
            phase = 0;
        }
    }
}
void MatrixConvolver::processStaticDouble(const float* left, const float* right,
                                         double* outLeft, double* outRight, std::size_t frames) noexcept
{
    if (!ready || transitionsEnabled)
    {
        std::fill_n(outLeft, frames, 0.0); std::fill_n(outRight, frames, 0.0); return;
    }
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const auto l = left[frame], r = right[frame];
        const auto yl = outputBlock[0][phase], yr = outputBlock[1][phase];
        outLeft[frame] = std::isfinite(yl) ? yl : 0.0;
        outRight[frame] = std::isfinite(yr) ? yr : 0.0;
        inputBlock[0][phase] = std::isfinite(l) ? double(l) : 0.0;
        inputBlock[1][phase] = std::isfinite(r) ? double(r) : 0.0;
        if (++phase == partition) { processPartition(); phase = 0; }
    }
}
} // namespace aura
