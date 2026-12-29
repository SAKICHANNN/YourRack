#include "TruePeakMeter.h"
#include "TruePeakCoefficients.h"
#if defined(AURA_TRUE_PEAK_AVX)
#include <windows.h>
#endif
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace aura
{
TruePeakMeter::TruePeakMeter() noexcept
{
#if defined(AURA_TRUE_PEAK_AVX)
    if (IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE)) processBlock = &TruePeakMeter::processAvx;
#endif
}

double TruePeakMeter::processBaseline(const float* left, const float* right, std::size_t frames) noexcept
{
    return processWith(left, right, frames, [](const double* newest)
    {
        std::array<double, 8> phases{};
#if defined(_M_X64) || defined(__x86_64__)
        __m128d sum01 = _mm_setzero_pd(), sum23 = _mm_setzero_pd();
        __m128d sum45 = _mm_setzero_pd(), sum67 = _mm_setzero_pd();
        for (std::size_t tap = 0; tap < historyFrames; ++tap)
        {
            const auto sample = _mm_set1_pd(newest[-std::ptrdiff_t(tap)]);
            const auto* coefficients = detail::truePeakCoefficients[tap].data();
            sum01 = _mm_add_pd(sum01, _mm_mul_pd(_mm_loadu_pd(coefficients), sample));
            sum23 = _mm_add_pd(sum23, _mm_mul_pd(_mm_loadu_pd(coefficients + 2), sample));
            sum45 = _mm_add_pd(sum45, _mm_mul_pd(_mm_loadu_pd(coefficients + 4), sample));
            sum67 = _mm_add_pd(sum67, _mm_mul_pd(_mm_loadu_pd(coefficients + 6), sample));
        }
        _mm_storeu_pd(phases.data(), sum01);
        _mm_storeu_pd(phases.data() + 2, sum23);
        _mm_storeu_pd(phases.data() + 4, sum45);
        _mm_storeu_pd(phases.data() + 6, sum67);
#elif defined(__aarch64__) && defined(__ARM_NEON)
        auto sum01 = vdupq_n_f64(0.0), sum23 = vdupq_n_f64(0.0);
        auto sum45 = vdupq_n_f64(0.0), sum67 = vdupq_n_f64(0.0);
        for (std::size_t tap = 0; tap < historyFrames; ++tap)
        {
            const auto sample = newest[-std::ptrdiff_t(tap)];
            const auto* coefficients = detail::truePeakCoefficients[tap].data();
            sum01 = vfmaq_n_f64(sum01, vld1q_f64(coefficients), sample);
            sum23 = vfmaq_n_f64(sum23, vld1q_f64(coefficients + 2), sample);
            sum45 = vfmaq_n_f64(sum45, vld1q_f64(coefficients + 4), sample);
            sum67 = vfmaq_n_f64(sum67, vld1q_f64(coefficients + 6), sample);
        }
        vst1q_f64(phases.data(), sum01);
        vst1q_f64(phases.data() + 2, sum23);
        vst1q_f64(phases.data() + 4, sum45);
        vst1q_f64(phases.data() + 6, sum67);
#else
        for (std::size_t tap = 0; tap < historyFrames; ++tap)
            for (std::size_t phase = 0; phase < phases.size(); ++phase)
                phases[phase] += detail::truePeakCoefficients[tap][phase] * newest[-std::ptrdiff_t(tap)];
#endif
        double peak = 0.0;
        for (std::size_t phase = 0; phase < 7; ++phase)
            peak = (std::max)(peak, std::abs(phases[phase]));
        return peak;
    });
}
}
