#include "TruePeakMeter.h"
#include "TruePeakCoefficients.h"
#include <immintrin.h>

namespace aura
{
double TruePeakMeter::processAvx(const float* left, const float* right, std::size_t frames) noexcept
{
    return processWith(left, right, frames, [](const double* newest)
    {
        // Two independent tap sums shorten the add dependency chains. Use
        // the same double coefficients and separate multiply and add.
        auto lowEven = _mm256_setzero_pd(), lowOdd = _mm256_setzero_pd();
        auto highEven = _mm256_setzero_pd(), highOdd = _mm256_setzero_pd();
        for (std::size_t tap = 0; tap < historyFrames; tap += 2)
        {
            const auto even = _mm256_broadcast_sd(newest - tap);
            const auto odd = _mm256_broadcast_sd(newest - tap - 1);
            const auto* evenCoefficients = detail::truePeakCoefficients[tap].data();
            const auto* oddCoefficients = detail::truePeakCoefficients[tap + 1].data();
            lowEven = _mm256_add_pd(lowEven, _mm256_mul_pd(_mm256_loadu_pd(evenCoefficients), even));
            highEven = _mm256_add_pd(highEven, _mm256_mul_pd(_mm256_loadu_pd(evenCoefficients + 4), even));
            lowOdd = _mm256_add_pd(lowOdd, _mm256_mul_pd(_mm256_loadu_pd(oddCoefficients), odd));
            highOdd = _mm256_add_pd(highOdd, _mm256_mul_pd(_mm256_loadu_pd(oddCoefficients + 4), odd));
        }
        const auto sign = _mm256_set1_pd(-0.0);
        const auto low = _mm256_andnot_pd(sign, _mm256_add_pd(lowEven, lowOdd));
        const auto high = _mm256_andnot_pd(sign, _mm256_add_pd(highEven, highOdd));
        // The eighth lane is zero, so including it preserves the maximum.
        const auto pairs = _mm256_max_pd(low, high);
        const auto halves = _mm_max_pd(_mm256_castpd256_pd128(pairs), _mm256_extractf128_pd(pairs, 1));
        return _mm_cvtsd_f64(_mm_max_sd(halves, _mm_unpackhi_pd(halves, halves)));
    });
}
}
