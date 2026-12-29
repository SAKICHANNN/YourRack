#include "ClockBridge.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <numeric>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

namespace aura
{
namespace
{
bool digitalSilence(float left, float right) noexcept
{
    return ((std::bit_cast<uint32_t>(left) | std::bit_cast<uint32_t>(right)) & 0x7fffffffu) == 0;
}
}
#if defined(_M_X64) || defined(__x86_64__)
namespace
{
inline __m128d loadPair(const float* samples) noexcept
{
    int64_t pair;
    std::memcpy(&pair, samples, sizeof pair);
    return _mm_cvtps_pd(_mm_castsi128_ps(_mm_cvtsi64_si128(pair)));
}

inline __m128d accumulateStereoSpan(__m128d sum, const float* left, const float* right,
                                  const double* a, const double* b, int count, double blend) noexcept
{
    const auto blendPair = _mm_set1_pd(blend);
    int tap = 0;
    for (; tap + 1 < count; tap += 2)
    {
        const auto first = _mm_loadu_pd(a + tap);
        const auto weights = _mm_add_pd(first, _mm_mul_pd(blendPair, _mm_sub_pd(_mm_loadu_pd(b + tap), first)));
        const auto l = loadPair(left + tap);
        const auto r = loadPair(right + tap);
        // Each accumulator lane is one channel. Add taps in source order.
        sum = _mm_add_pd(sum, _mm_mul_pd(_mm_unpacklo_pd(weights, weights), _mm_unpacklo_pd(l, r)));
        sum = _mm_add_pd(sum, _mm_mul_pd(_mm_unpackhi_pd(weights, weights), _mm_unpackhi_pd(l, r)));
    }
    if (tap < count)
    {
        const auto weight = a[tap] + blend * (b[tap] - a[tap]);
        sum = _mm_add_pd(sum, _mm_mul_pd(_mm_set1_pd(weight), _mm_set_pd(right[tap], left[tap])));
    }
    return sum;
}

// Two independent accumulators let the core overlap the tap-ordered sums.
// The caller has checked that neither window crosses the ring boundary and
// both windows fit the acquired input. Keep the existing per-frame store order.
void accumulateStereoPair(float* const data[2], uint32_t output,
                          const float* leftStart, const float* rightStart,
                          const float* nextLeft, const float* nextRight,
                          const double* phaseRow, const double* nextPhaseRow,
                          int taps, double blend, double nextBlend) noexcept
{
    const auto blend0 = _mm_set1_pd(blend), blend1 = _mm_set1_pd(nextBlend);
    const auto* phaseEnd = phaseRow + taps;
    const auto* nextPhaseEnd = nextPhaseRow + taps;
    __m128d sum0 = _mm_setzero_pd(), sum1 = _mm_setzero_pd();
    for (int tap = 0; tap < taps; tap += 2)
    {
        const auto first0 = _mm_loadu_pd(phaseRow + tap), first1 = _mm_loadu_pd(nextPhaseRow + tap);
        const auto weights0 = _mm_add_pd(first0, _mm_mul_pd(blend0, _mm_sub_pd(_mm_loadu_pd(phaseEnd + tap), first0)));
        const auto weights1 = _mm_add_pd(first1, _mm_mul_pd(blend1, _mm_sub_pd(_mm_loadu_pd(nextPhaseEnd + tap), first1)));
        const auto left0 = loadPair(leftStart + tap), left1 = loadPair(nextLeft + tap);
        const auto right0 = loadPair(rightStart + tap), right1 = loadPair(nextRight + tap);
        sum0 = _mm_add_pd(sum0, _mm_mul_pd(_mm_unpacklo_pd(weights0, weights0), _mm_unpacklo_pd(left0, right0)));
        sum1 = _mm_add_pd(sum1, _mm_mul_pd(_mm_unpacklo_pd(weights1, weights1), _mm_unpacklo_pd(left1, right1)));
        sum0 = _mm_add_pd(sum0, _mm_mul_pd(_mm_unpackhi_pd(weights0, weights0), _mm_unpackhi_pd(left0, right0)));
        sum1 = _mm_add_pd(sum1, _mm_mul_pd(_mm_unpackhi_pd(weights1, weights1), _mm_unpackhi_pd(left1, right1)));
    }
    const auto frame0 = _mm_cvtpd_ps(sum0), frame1 = _mm_cvtpd_ps(sum1);
    data[0][output] = _mm_cvtss_f32(frame0);
    data[1][output] = _mm_cvtss_f32(_mm_shuffle_ps(frame0, frame0, _MM_SHUFFLE(1, 1, 1, 1)));
    data[0][output + 1] = _mm_cvtss_f32(frame1);
    data[1][output + 1] = _mm_cvtss_f32(_mm_shuffle_ps(frame1, frame1, _MM_SHUFFLE(1, 1, 1, 1)));
}
}
#endif

static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<double>::is_always_lock_free
              && std::atomic<uint32_t>::is_always_lock_free && std::atomic<ClockBridge::Status>::is_always_lock_free);
double ClockBridge::besselI0(double x) noexcept
{
    double sum = 1, term = 1;
    for (int k = 1; k < 60; ++k) { term *= x * x / (4.0 * k * k); sum += term; if (term < sum * 1e-17) break; }
    return sum;
}
uint32_t ClockBridge::minimumTrackingTarget(double inRate, double outRate, uint32_t outputFrames) noexcept
{
    const auto lookahead = filterLookaheadForRates(inRate, outRate);
    if (!lookahead || !outputFrames || outputFrames > 8192) return 0;
    // At c=0 the lower guard is T/2 + .0025*inputRate + detection.
    // Keep the normal band's lower edge .75*T above that boundary.
    const double detection = .001 * outputFrames * inRate / outRate + 1;
    return uint32_t(std::ceil(std::max(double(4 * lookahead),
                                      4 * (.0025 * inRate + detection))));
}
bool ClockBridge::prepare(double inRate, double outRate, uint32_t maximum, uint32_t desired, bool correction,
    bool recovery, bool reserve, bool rateExperiment, double captureDeviceRate, bool enableIdleRecovery,
    bool trimStartupSilence, bool enableSilentRetarget)
{
    status.store(Status::unprepared);
    silentRetargetEnabled = false;
    silentRetargetTicket = silentRetargetRemaining = 0;
    silentRetargetCommand.store(0, std::memory_order_relaxed);
    silentRetargetTarget.store(0, std::memory_order_relaxed);
    silentRetargetDirtyEnd.store(0, std::memory_order_relaxed);
    silentRetargetTrimmed.store(0, std::memory_order_relaxed);
    silentRetargetInserted.store(0, std::memory_order_relaxed);
    firstCapacityRejection = {};
    startupTrimmedCount.store(0, std::memory_order_relaxed);
    retainedDriverPair = {}; revokeDriverPrior();
    retainedDriverRelative = retainedDriverOutputAge = 0;
    retainedDriverDeadlineQpc = driverDeadlineAnchorQpc = 0;
    const auto selectedLookahead = filterLookaheadForRates(inRate, outRate);
    if (!selectedLookahead || (captureDeviceRate != 0 && (!supportedAudioSampleRate(captureDeviceRate) || reserve || rateExperiment))
        || maximum == 0 || maximum > 65536
        || desired < uint32_t(4 * selectedLookahead) || desired > 131072) return false;
    if (correction && !reserve && !rateExperiment && desired < minimumTrackingTarget(inRate, outRate)) return false;
    filterLookahead = selectedLookahead; filterTaps = 2 * filterLookahead;
    inputRate = inRate; outputRate = outRate; nominalRatio = inputRate / outputRate;
    captureDriverPositionScale = captureDeviceRate == 0 ? 1 : inputRate / captureDeviceRate;
    maxPush = maximum; target = desired; driftCorrection = correction;
    startupTrimStep = trimStartupSilence && !reserve && !rateExperiment && captureDeviceRate == 0
        ? uint32_t(inputRate) / std::gcd(uint32_t(inputRate), uint32_t(outputRate)) : 0;
    capacity = 1;
    const uint32_t required = 4 * target + maxPush + 2 * uint32_t(filterTaps);
    while (capacity < required) capacity *= 2;
    mask = capacity - 1;
    try { left.assign(capacity,0); right.assign(capacity,0); coefficients.resize(size_t(phases + 1) * filterTaps); }
    catch (...) { return false; }
    // Transition band is deliberately reserved below the lower Nyquist. Ratio
    // excursions are only +/-500 ppm, well inside this 6% anti-alias guard band.
    const double cutoff = .94 * std::min(1.0, outRate / inRate);
    constexpr double beta = 10.5;
    const double denominator = besselI0(beta);
    static_assert(phases % 2 == 0);
    for (int phase = 0; phase <= phases / 2; ++phase)
    {
        const double f = (double)phase / phases;
        auto* row = coefficients.data() + size_t(phase) * filterTaps;
        for (int tap = 0; tap < filterTaps; ++tap)
        {
            const double x = tap - (filterLookahead - 1) - f;
            const double relative = x / filterLookahead;
            const double window = std::abs(relative) <= 1 ? besselI0(beta * std::sqrt(std::max(0.0,1-relative*relative))) / denominator : 0;
            const double angle = std::numbers::pi * cutoff * x;
            const double sinc = std::abs(angle) < 1e-14 ? 1 : std::sin(angle) / angle;
            row[tap] = cutoff * sinc * window;
        }
        // Reversing the taps and complementing the fractional phase negates
        // x. Both the sinc and Kaiser window are even functions of x.
        if (phase < phases / 2)
            std::reverse_copy(row, row + filterTaps, coefficients.data() + size_t(phases - phase) * filterTaps);
    }
    // Keep each phase's original tap-order sum, including reflected phases.
    for (int phase = 0; phase <= phases; ++phase)
    {
        auto* row = coefficients.data() + size_t(phase) * filterTaps;
        const auto sum = std::accumulate(row, row + filterTaps, 0.0);
        for (int tap = 0; tap < filterTaps; ++tap) row[tap] /= sum;
    }
    // Explicit zero history makes output index zero correspond to source index
    // zero unless startup can safely shorten a verified digital-zero prefix.
    // Future lookahead comes from the startup prefill, not invented samples.
    writeHead = cursor = filterLookahead - 1;
    publishedHead.store(writeHead); publishedTail.store(0);
    fraction = integral = filteredError = currentCorrection = 0;
    publicationRepairSequence.store(0); publicationSeenRepairSequence = 0;
    publicationEstimate = 0; publicationGuardSide = 0;
    publicationInventoryInitialized = false; publicationInventoryFiltered = 0;
    resetPublicationWindow();
    publicationTracking = correction && !reserve && !rateExperiment;
    experimentalClockRate = rateExperiment;
    captureDriverWindow = {}; renderDriverWindow = {}; driverPair = {};
    captureDriverEpoch = renderDriverEpoch = 1;
    captureDriverLastFrame = captureDriverLastQpc = 0;
    renderDriverFrequency = renderDriverObservedQpc = renderDriverLastFrame = renderDriverProgressQpc = 0;
    renderDriverProgressAge = 0;
    captureDriverHasProgress = renderDriverHasProgress = false;
    captureSourceEpoch = captureSourceLastFrame = 0; captureSourceHasFrame = false;
    renderIdentityFrame = renderIdentityFrequency = 0; renderIdentityHasFrame = false;
    initialAcquisition = InitialAcquisition::waiting;
    acquisitionCaptureEpoch = acquisitionRenderEpoch = acquisitionFirstFullBin = acquisitionDeadlineQpc = 0;
    driverCaptureSequence.store(0); driverCaptureEpoch.store(captureDriverEpoch);
    driverCaptureBin.store(0); driverCaptureProgressQpc.store(0); driverCaptureRate.store(0);
    driverCaptureProgressState.store(0);
    driverCaptureSourceEpoch.store(0);
    guardFilter = guardIntegral = 0; guardSide = 0;
    captureClockSequence.store(0); capturePublishedQpc.store(0); captureRateHz.store(0);
    captureAnchorFrame = captureAnchorQpc = captureLastFrame = captureLastQpc = 0;
    renderAnchorFrame = renderAnchorQpc = renderLastFrame = renderLastQpc = 0;
    renderFrequency = renderObservedQpc = 0; renderRateHz = 0;
    clockRatePathSnapshot.store(0); clockRateFallbackSnapshot.store(0);
    clockReadinessFailureSnapshot.store(0); clockCapturePpmSnapshot.store(0); clockRenderPpmSnapshot.store(0);
    startupFrames = 0; startupErrorWeighted = 0;
    startupReferenceDecided = false; startupReference = 0;
    startupMinimumFill = 1e30; startupMaximumFill = -1e30; startupQuantum = 0;
    startupAdmission.store(0); startupReferenceSnapshot.store(0);
    startupReferenceModeSnapshot.store(0);
    retainStartupReserve = reserve; reserveReferenceDecided = false;
    reserveAdmission.store(0); captureCadence.store(0);
    capturePacketFrames = capturePacketCount = 0; capturePacketSizeStable = true;
    reserveFrames = 0; reserveErrorWeighted = 0; reserveMinimumFill = 1e30; reserveMaximumFill = -1e30;
    reserveFramesSnapshot.store(0); reserveMeanSnapshot.store(0); reserveMinimumSnapshot.store(0);
    startupInitialSnapshot.store(0); startupMeanSnapshot.store(0); startupFramesSnapshot.store(0);
    recoveryBudget = recovery ? uint32_t(std::ceil(double(target) * outputRate / inputRate)) : 0;
    idleRecoveryBudget = recovery && enableIdleRecovery ? uint32_t(outputRate / 4) : 0;
    silenceProofFrames = uint32_t(std::ceil(outputRate / 2)); sourceSilentFrames = 0; idleTrimCredit = 0;
    idleBudgetUsed = resumedProgrammeFrames = 0; idleRearmBlocked = false;
    uncleanIdleInputEnd.store(0, std::memory_order_relaxed);
    recoveryCount.store(0); programmeInsertedCount.store(0); idleInsertedCount.store(0); idleTrimmedCount.store(0); recovering.store(false);
    fadeOutPosition = 64; fadeInRemaining = 0; lastInput[0] = lastInput[1] = 0;
    underflowCount.store(0); overflowCount.store(0); pushedCount.store(0); renderedCount.store(0);
    // Startup trimming is priming-only. Live retargeting can begin only
    // after that phase has ended, with its own proof of a clean silent span.
    silentRetargetEnabled = enableSilentRetarget && publicationTracking
        && captureDeviceRate == 0 && !idleRecoveryBudget && target % silentRetargetQuantum == 0;
    silentRetargetTarget.store(target, std::memory_order_relaxed);
    occupancySnapshot.store(0); ppmSnapshot.store(0); status.store(Status::priming,std::memory_order_release);
    return true;
}
void ClockBridge::invalidateCaptureClock() noexcept
{
    if (publicationTracking)
    {
        captureDriverWindow = {}; ++captureDriverEpoch;
        captureDriverLastFrame = captureDriverLastQpc = 0;
        captureDriverHasProgress = false;
        publishDriverCapture();
        return;
    }
    if (!experimentalClockRate) return;
    captureClockSequence.fetch_add(1, std::memory_order_acq_rel);
    captureRateHz.store(0, std::memory_order_release);
    capturePublishedQpc.store(0, std::memory_order_release);
    captureAnchorFrame = captureAnchorQpc = captureLastFrame = captureLastQpc = 0;
    captureClockSequence.fetch_add(1, std::memory_order_release);
}
// Cumulative frame/time slope separates device chronology from publication jitter.
// Monotonicity and <=500ppm rate admission are experimental validity checks, not audio pass criteria.
void ClockBridge::observeCaptureClock(uint64_t frame,uint64_t qpc) noexcept
{
    if (publicationTracking)
    {
        const bool invalidTime = !qpc || (captureDriverLastQpc && qpc <= captureDriverLastQpc);
        // Device-frame identity is checked independently BEFORE QPC admission:
        // a combined frame/time regression must not look like metadata alone.
        if (captureSourceHasFrame && frame <= captureSourceLastFrame) invalidateDriverSource();
        captureSourceLastFrame = frame; captureSourceHasFrame = true;
        if (invalidTime)
        { invalidateCaptureClock(); return; }
        if (captureDriverLastQpc && (frame <= captureDriverLastFrame || qpc - captureDriverLastQpc > 1000000))
            invalidateCaptureClock();
        // Discard the startup zero position; it cannot anchor stopped time.
        if (!captureDriverLastQpc && !frame) return;
        captureDriverHasProgress = captureDriverHasProgress || captureDriverLastQpc != 0;
        captureDriverLastFrame = frame; captureDriverLastQpc = qpc;
        captureDriverWindow.observe(frame, qpc, captureDriverPositionScale, inputRate, .0005);
        publishDriverCapture();
        return;
    }
    if (!experimentalClockRate) return;
    // Bounded one-attempt consumer snapshot. All payloads remain lock-free atomics;
    // an epoch reset cannot combine an old rate with a newly fresh timestamp.
    captureClockSequence.fetch_add(1,std::memory_order_acq_rel);
    const bool invalidTime=!qpc || (captureLastQpc && qpc<=captureLastQpc);
    const bool positionReset=captureLastQpc && frame<=captureLastFrame;
    if(invalidTime || positionReset)
    {
        captureRateHz.store(0,std::memory_order_release);
        capturePublishedQpc.store(0,std::memory_order_release);
        captureAnchorFrame=captureAnchorQpc=captureLastFrame=captureLastQpc=0;
    }
    if(!invalidTime)
    {
        // A real position reset with increasing QPC starts at the current record.
        // Invalid/retrograde QPC is discarded; the next valid record starts anew.
        if(!captureAnchorQpc) { captureAnchorQpc=qpc; captureAnchorFrame=frame; }
        captureLastQpc=qpc;captureLastFrame=frame;
        capturePublishedQpc.store(qpc,std::memory_order_release);
        if(qpc-captureAnchorQpc>=10000000)
        {
            const double rate=double(frame-captureAnchorFrame)*1e7/double(qpc-captureAnchorQpc);
            captureRateHz.store(std::abs(rate/inputRate-1)<=.0005 ? rate : 0,std::memory_order_release);
        }
    }
    captureClockSequence.fetch_add(1,std::memory_order_release);
}
void ClockBridge::observeRenderClock(uint64_t position, uint64_t frequency,
                                     uint64_t qpc, bool accurate) noexcept
{
    if (publicationTracking)
    {
        if (accurate && frequency)
        {
            const bool identityChanged = (renderIdentityFrequency && frequency != renderIdentityFrequency)
                || (renderIdentityHasFrame && position < renderIdentityFrame);
            if (identityChanged) { revokeDriverPrior(); driverDeadlineAnchorQpc = 0; }
            renderIdentityFrequency = frequency; renderIdentityFrame = position;
            renderIdentityHasFrame = true;
        }
        // An exact duplicate tuple is no new progress/freshness observation.
        if (accurate && qpc && qpc == renderDriverObservedQpc
            && frequency == renderDriverFrequency && position == renderDriverLastFrame) return;
        if (!accurate || !frequency || !qpc || (renderDriverFrequency && frequency != renderDriverFrequency)
            || (renderDriverObservedQpc && qpc <= renderDriverObservedQpc)
            || (renderDriverProgressQpc && position < renderDriverLastFrame))
        { resetDriverRender(); return; }
        renderDriverObservedQpc = qpc; renderDriverFrequency = frequency;
        if (!renderDriverProgressQpc && !position) return;
        if (renderDriverProgressQpc && position == renderDriverLastFrame)
        {
            if (qpc - renderDriverProgressQpc > 1000000)
            {
                renderDriverWindow = {}; driverPair = {}; ++renderDriverEpoch;
                renderDriverHasProgress = false;
                if (initialAcquisition == InitialAcquisition::acquiring) initialAcquisition = InitialAcquisition::finished;
            }
            return;
        }
        if (renderDriverProgressQpc && qpc - renderDriverProgressQpc > 1000000)
        {
            renderDriverWindow = {}; driverPair = {}; ++renderDriverEpoch;
            renderDriverHasProgress = false;
            if (initialAcquisition == InitialAcquisition::acquiring) initialAcquisition = InitialAcquisition::finished;
        }
        renderDriverHasProgress = renderDriverHasProgress || (renderDriverProgressQpc
            && qpc - renderDriverProgressQpc <= 1000000);
        driverDeadlineAnchorQpc = std::max(driverDeadlineAnchorQpc, qpc);
        renderDriverLastFrame = position; renderDriverProgressQpc = qpc;
        renderDriverProgressAge = 0;
        renderDriverWindow.observe(position, qpc, outputRate / double(frequency), outputRate, .001);
        return;
    }
    if (!experimentalClockRate) return;
    // Legal equal positions do not provide a zero-rate sample. Track only their
    // observation time; invalidate readiness after 100ms without real progress.
    const auto clear = [&]() noexcept {
        renderRateHz = 0; renderFrequency = 0;
        renderAnchorFrame = renderAnchorQpc = renderLastFrame = renderLastQpc = renderObservedQpc = 0;
    };
    if (!accurate || !frequency || !qpc || (renderFrequency && frequency != renderFrequency)
        || (renderObservedQpc && qpc <= renderObservedQpc)
        || (renderLastQpc && position < renderLastFrame))
    { clear(); return; }
    renderObservedQpc = qpc;
    renderFrequency = frequency;
    // A new stream can remain at zero before/after Start. Its wall-clock
    // waiting interval is not device-clock progress and cannot enter the slope.
    // Anchor only the first actual positive GetPosition/GetFrequency record.
    if (!renderAnchorQpc && !position) return;
    if (renderLastQpc && position == renderLastFrame)
    {
        if (qpc - renderLastQpc > 1000000) renderRateHz = 0;
        return;
    }
    // This actual positive position starts the epoch; no PCM-frame inference.
    if (!renderAnchorQpc) { renderAnchorQpc = qpc; renderAnchorFrame = position; }
    renderLastQpc = qpc; renderLastFrame = position;
    if (qpc - renderAnchorQpc >= 10000000)
    {
        const double normalized = double(position - renderAnchorFrame) * 1e7
            / double(qpc - renderAnchorQpc) / double(frequency);
        renderRateHz = std::abs(normalized - 1) <= .001 ? outputRate * normalized : 0;
    }
}

void ClockBridge::DriverWindow::observe(uint64_t position, uint64_t qpc, double scale,
                                       double nominal, double admission) noexcept
{
    constexpr uint64_t binTicks = 80000000;
    const auto nextBin = qpc / binTicks;
    if (samples && nextBin != bin)
    {
        closedBin = bin; closedRate = 0;
        // Both edges may miss up to one allowed 100ms observation gap. The
        // initial partial bin is never admitted, even with a plausible slope.
        if (completeBin && nextBin == bin + 1 && lastQpc - firstQpc >= 78000000 && m2X > 0)
        {
            const double rate = covXY / m2X;
            if (std::isfinite(rate) && rate > 0 && std::abs(rate / nominal - 1) <= admission) closedRate = rate;
        }
        rejectedFullBin = completeBin && !(closedRate > 0);
        completeBin = nextBin == bin + 1;
        samples = 0; meanX = meanY = m2X = covXY = 0;
    }
    if (!samples) { bin = nextBin; originPosition = position; firstQpc = qpc; }
    const double x = double(qpc - firstQpc) / 1e7;
    const double y = double(position - originPosition) * scale;
    const double n = double(++samples), dx = x - meanX, dy = y - meanY;
    const double nextX = meanX + dx / n, nextY = meanY + dy / n;
    m2X += dx * (x - nextX); covXY += dx * (y - nextY);
    meanX = nextX; meanY = nextY; lastQpc = qpc;
}
void ClockBridge::publishDriverCapture() noexcept
{
    // Sequence and all payload operations share the SC order; no producer
    // field is read by the consumer, and no retry or callback allocation occurs.
    driverCaptureSequence.fetch_add(1);
    driverCaptureRate.store(captureDriverWindow.closedRate);
    driverCaptureBin.store(captureDriverWindow.closedBin);
    driverCaptureEpoch.store(captureDriverEpoch);
    driverCaptureSourceEpoch.store(captureSourceEpoch);
    driverCaptureProgressQpc.store(captureDriverLastQpc);
    driverCaptureProgressState.store((captureDriverHasProgress ? 1u : 0u)
        | (captureDriverWindow.rejectedFullBin ? 2u : 0u));
    driverCaptureSequence.fetch_add(1);
}
void ClockBridge::invalidateDriverSource() noexcept
{
    ++captureSourceEpoch; captureSourceHasFrame = false;
    // The same SC payload must publish this epoch before any affected PCM head.
    invalidateCaptureClock();
}
void ClockBridge::resetDriverRender() noexcept
{
    renderDriverWindow = {}; driverPair = {}; ++renderDriverEpoch;
    renderDriverFrequency = renderDriverObservedQpc = renderDriverLastFrame = renderDriverProgressQpc = 0;
    renderDriverProgressAge = 0;
    renderDriverHasProgress = false;
    if (initialAcquisition == InitialAcquisition::acquiring) initialAcquisition = InitialAcquisition::finished;
}
void ClockBridge::beginRenderClockEpoch() noexcept
{
    resetDriverRender();
    revokeDriverPrior();
    driverDeadlineAnchorQpc = 0;
    renderIdentityFrame = renderIdentityFrequency = 0;
    renderIdentityHasFrame = false;
    renderRateHz = 0;
    renderAnchorFrame = renderAnchorQpc = renderLastFrame = renderLastQpc = renderFrequency = renderObservedQpc = 0;
}
void ClockBridge::revokeDriverPrior() noexcept
{
    retainedDriverEligible = retainedDriverHolding = false;
    // Keep retainedDriverPair, including its key: the same old bin cannot rearm.
}
bool ClockBridge::selectDriverPrior(bool ready, bool coherent, double dt) noexcept
{
    // An incoherent read skips selection, never the first-unavailable latch or
    // elapsed budget. Ready callbacks with the old key do not renew that budget.
    if (!ready && retainedDriverEligible && !retainedDriverHolding)
    {
        if (!driverDeadlineAnchorQpc) { revokeDriverPrior(); return false; }
        retainedDriverDeadlineQpc = (driverDeadlineAnchorQpc / 80000000 + 2) * 80000000 + 1000000;
        retainedDriverOutputAge = 0; retainedDriverHolding = true;
    }
    if (retainedDriverHolding) retainedDriverOutputAge += dt;
    if (retainedDriverHolding && (retainedDriverOutputAge >= 16.1
        || driverDeadlineAnchorQpc >= retainedDriverDeadlineQpc
        || renderDriverObservedQpc >= retainedDriverDeadlineQpc)) revokeDriverPrior();
    // Attempted output time is a conservative audio-extent ceiling, not wall
    // time. It keeps expiry enforceable when the driver QPC disappears/resets.
    return !ready && coherent && retainedDriverEligible;
}
void ClockBridge::commitDriverPrior(const DriverPair& pair, double relative) noexcept
{
    const bool sameKey = retainedDriverPair.valid && pair.captureEpoch == retainedDriverPair.captureEpoch
        && pair.renderEpoch == retainedDriverPair.renderEpoch && pair.bin == retainedDriverPair.bin
        && pair.sourceEpoch == retainedDriverPair.sourceEpoch;
    if (sameKey) return;
    retainedDriverPair = pair; retainedDriverRelative = relative;
    retainedDriverEligible = true; retainedDriverHolding = false;
    retainedDriverOutputAge = 0; retainedDriverDeadlineQpc = 0;
}
bool ClockBridge::selectInitialAcquisition(bool ready, bool coherent, uint32_t captureProgress,
    uint64_t captureQpc, uint64_t captureEpoch, uint64_t captureBin, double captureRate,
    uint32_t failures) noexcept
{
    if (initialAcquisition == InitialAcquisition::finished) return false;
    if (ready || (initialAcquisition == InitialAcquisition::acquiring
        && renderDriverObservedQpc >= acquisitionDeadlineQpc))
    { initialAcquisition = InitialAcquisition::finished; return false; }
    // A concurrent one-attempt read is unavailable, not a reset. It must never
    // renew the deadline or combine a partly published epoch with progress.
    if (!coherent) return false;
    if ((captureProgress & 2u) || renderDriverWindow.rejectedFullBin)
    { initialAcquisition = InitialAcquisition::finished; return false; }
    if (initialAcquisition == InitialAcquisition::acquiring
        && (captureEpoch != acquisitionCaptureEpoch || renderDriverEpoch != acquisitionRenderEpoch))
    { initialAcquisition = InitialAcquisition::finished; return false; }
    const bool failedProgress = !(captureProgress & 1u) || !renderDriverHasProgress || !captureQpc
        || !renderDriverProgressQpc || (failures & (16u | 32u | 64u));
    const bool ahead = captureQpc > renderDriverObservedQpc;
    if (failedProgress || (ahead && captureQpc - renderDriverObservedQpc > 1000000))
    {
        if (initialAcquisition == InitialAcquisition::acquiring) initialAcquisition = InitialAcquisition::finished;
        return false;
    }
    if (ahead) return false; // Brief callback ordering skips only this selection.
    if (initialAcquisition == InitialAcquisition::waiting)
    {
        const auto bin = renderDriverObservedQpc / 80000000;
        acquisitionCaptureEpoch = captureEpoch; acquisitionRenderEpoch = renderDriverEpoch;
        acquisitionFirstFullBin = bin + 1;
        acquisitionDeadlineQpc = (bin + 2) * 80000000 + 1000000;
        initialAcquisition = InitialAcquisition::acquiring;
    }
    if ((captureBin >= acquisitionFirstFullBin && !(captureRate > 0))
        || (renderDriverWindow.closedBin >= acquisitionFirstFullBin && !(renderDriverWindow.closedRate > 0)))
    { initialAcquisition = InitialAcquisition::finished; return false; }
    // This is a finite nominal prior, never a provisional slope or calibration.
    return true;
}
bool ClockBridge::driverAuthority(DriverPair& pair, uint32_t& failures, double& capturePpm,
                                   double& renderPpm, double& relative, bool& initialNominal,
                                   bool& coherent, uint64_t& sourceEpoch) noexcept
{
    const auto sequence = driverCaptureSequence.load();
    const double captureRate = driverCaptureRate.load();
    const auto captureBin = driverCaptureBin.load(), captureEpoch = driverCaptureEpoch.load();
    const auto captureQpc = driverCaptureProgressQpc.load();
    const auto captureProgress = driverCaptureProgressState.load();
    sourceEpoch = driverCaptureSourceEpoch.load();
    coherent = !(sequence & 1) && sequence == driverCaptureSequence.load();
    const double renderRate = renderDriverWindow.closedRate;
    capturePpm = coherent && captureRate > 0 ? (captureRate / inputRate - 1) * 1e6 : 0;
    renderPpm = renderRate > 0 ? (renderRate / outputRate - 1) * 1e6 : 0;
    if (!coherent || pair.captureEpoch != captureEpoch || pair.renderEpoch != renderDriverEpoch || pair.sourceEpoch != sourceEpoch)
        pair = {};
    if (coherent && captureRate > 0 && renderRate > 0 && captureBin == renderDriverWindow.closedBin)
        pair = {captureEpoch, renderDriverEpoch, captureBin, sourceEpoch, captureRate, renderRate, true};
    // Carry an already matched pair across the order skew of one bin closure,
    // only while both endpoints still make fresh actual position progress.
    if (pair.valid && (renderDriverObservedQpc / 80000000 > pair.bin + 2 || renderDriverProgressAge > .1)) pair = {};
    relative = pair.valid ? pair.captureRate / pair.renderRate / nominalRatio - 1 : 0;
    failures = ((!captureQpc || !(captureRate > 0)) ? 1u : 0u)
        | (!(renderRate > 0) ? 2u : 0u) | (!coherent ? 4u : 0u)
        | (captureQpc && renderDriverObservedQpc < captureQpc ? 8u : 0u)
        | (captureQpc && renderDriverObservedQpc >= captureQpc && renderDriverObservedQpc - captureQpc > 1000000 ? 16u : 0u)
        | (!renderDriverProgressQpc || renderDriverObservedQpc < renderDriverProgressQpc
            || renderDriverObservedQpc - renderDriverProgressQpc > 1000000 || renderDriverProgressAge > .1 ? 32u : 0u)
        | (std::abs(relative) > .0005 ? 64u : 0u) | (!pair.valid ? 128u : 0u);
    if (!failures)
    {
        capturePpm = (pair.captureRate / inputRate - 1) * 1e6;
        renderPpm = (pair.renderRate / outputRate - 1) * 1e6;
    }
    const bool ready = failures == 0;
    if ((coherent && ((retainedDriverPair.valid && sourceEpoch != retainedDriverPair.sourceEpoch)
        || (captureProgress & 2u))) || renderDriverWindow.rejectedFullBin || (failures & 64u)) revokeDriverPrior();
    initialNominal = selectInitialAcquisition(ready, coherent, captureProgress,
        captureQpc, captureEpoch, captureBin, captureRate, failures);
    return ready;
}

bool ClockBridge::push(const float* const data[2], uint32_t frames) noexcept
{
    return pushInput(data, frames, true);
}
bool ClockBridge::pushInput(const float* const data[2], uint32_t frames, bool clean) noexcept
{
    const auto statusBefore = status.load(std::memory_order_acquire);
    if (fault(statusBefore)) return false;
    if (!data || !data[0] || !data[1] || frames > maxPush)
    { status.store(Status::invalidCall,std::memory_order_release); return false; }
    const auto tail = publishedTail.load(std::memory_order_acquire);
    const auto used = writeHead - tail;
    const auto free = capacity - used;
    if (frames > free)
    {
        if (!firstCapacityRejection.present)
            firstCapacityRejection = {true, statusBefore, capacity, writeHead, tail, used, free,
                frames, pushedCount.load(std::memory_order_relaxed)};
        overflowCount.fetch_add(1,std::memory_order_relaxed); status.store(Status::overflow,std::memory_order_release); return false;
    }
    // Validate the entire block before publishing: invalid input never partly commits.
    for (uint32_t n = 0; n < frames; ++n) if (!std::isfinite(data[0][n]) || !std::isfinite(data[1][n]))
    { status.store(Status::invalidCall,std::memory_order_release); return false; }
    for (uint32_t n = 0; n < frames; ++n)
    { const auto index = (size_t)((writeHead + n) & mask); left[index] = data[0][n]; right[index] = data[1][n]; }
    writeHead += frames;
    if (frames && !clean)
    {
        if (idleRecoveryBudget) uncleanIdleInputEnd.store(writeHead, std::memory_order_release);
        if (silentRetargetEnabled) silentRetargetDirtyEnd.store(writeHead, std::memory_order_release);
    }
    pushedCount.fetch_add(frames,std::memory_order_relaxed); publishedHead.store(writeHead,std::memory_order_release);
    return true;
}
uint32_t ClockBridge::writableInputFrames() const noexcept
{
    if (fault(status.load(std::memory_order_acquire))) return 0;
    const auto used = writeHead - publishedTail.load(std::memory_order_acquire);
    return used <= capacity ? uint32_t(capacity - used) : 0;
}
bool ClockBridge::pushConvertedSpan(const float* const data[2], uint32_t frames, bool repaired) noexcept
{
    if (!repaired) return push(data, frames);
    if (fault(status.load(std::memory_order_acquire)) || frames > maxPush
        || !data || !data[0] || !data[1] || frames > writableInputFrames()) return false;
    for (uint32_t n = 0; n < frames; ++n)
        if (!std::isfinite(data[0][n]) || !std::isfinite(data[1][n])) return false;
    invalidateStartupObservation();
    if (publicationTracking) invalidateDriverSource();
    if (publicationTracking) publicationRepairSequence.fetch_add(1, std::memory_order_acq_rel);
    const bool accepted = pushInput(data, frames, false);
    if (publicationTracking) publicationRepairSequence.fetch_add(1, std::memory_order_release);
    return accepted;
}
bool ClockBridge::pushCapturePacket(const float* const data[2], uint32_t frames, bool clean) noexcept
{
    if (publicationTracking && !clean) invalidateDriverSource();
    if ((!retainStartupReserve && !experimentalClockRate) || status.load(std::memory_order_acquire) != Status::running)
        return pushInput(data, frames, clean);
    // A mismatched packet must invalidate optional learning before its head can
    // publish. The original reference remains eligible on this same chronology.
    if (!clean || (frames && capturePacketFrames && frames != capturePacketFrames))
    {
        capturePacketSizeStable = false;
        uint64_t observing = 0;
        reserveAdmission.compare_exchange_strong(observing, (uint64_t(3) << 32) | (!clean ? 16 : 32), std::memory_order_acq_rel);
    }
    if (!pushInput(data, frames, clean)) return false;
    if (frames && clean)
    {
        if (!capturePacketFrames) capturePacketFrames = frames;
        if (capturePacketSizeStable && capturePacketCount < UINT32_MAX) ++capturePacketCount;
        // Publish metadata after the successful PCM head. Render acquires this
        // first, then the head, so it cannot certify unpublished packet samples.
        captureCadence.store((uint64_t(capturePacketSizeStable ? capturePacketCount : 0) << 32)
            | capturePacketFrames, std::memory_order_release);
    }
    return true;
}
void ClockBridge::invalidateStartupObservation() noexcept
{
    if (retainStartupReserve || experimentalClockRate)
    {
        uint64_t observing = 0;
        reserveAdmission.compare_exchange_strong(observing, (uint64_t(3) << 32) | 64, std::memory_order_acq_rel);
    }
    uint64_t observing = 0;
    if (!startupAdmission.compare_exchange_strong(observing, uint64_t(3) << 32, std::memory_order_acq_rel)
        && (retainStartupReserve || experimentalClockRate) && observing == uint64_t(2) << 32)
    {
        // Original rejection may precede the optional decision. A loss racing
        // its adoption either invalidates state2 or follows an accepted seal.
        startupAdmission.compare_exchange_strong(observing, uint64_t(3) << 32, std::memory_order_acq_rel);
    }
}
void ClockBridge::silence(float* const data[2], uint32_t count) noexcept
{
    if (data) for (int c = 0; c < 2; ++c) if (data[c]) std::fill_n(data[c],count,0.0f);
}
ClockBridge::CaptureRepairResult ClockBridge::pushCaptureRepair(const float* const gap[2], uint32_t gapFrames,
    const float* const packet[2], uint32_t packetFrames) noexcept
{
    if (fault(status.load(std::memory_order_acquire))) return CaptureRepairResult::faulted;
    if (!gapFrames || !packetFrames || gapFrames > std::min(target, maxPush) || packetFrames > maxPush
        || !gap || !packet || !gap[0] || !gap[1] || !packet[0] || !packet[1]) return CaptureRepairResult::invalidData;
    const uint64_t total = uint64_t(gapFrames) + packetFrames;
    invalidateStartupObservation();
    const auto tail = publishedTail.load(std::memory_order_acquire);
    const uint64_t used = writeHead - tail;
    if (used > capacity || total > capacity - used) return CaptureRepairResult::noSpace;
    const uint64_t history = uint32_t(filterLookahead - 1);
    const uint64_t forward = used > history ? used - history : 0;
    // Fixed backlog allowance, never a larger hole or cumulative repair credit.
    const auto credit = uint32_t(startupAdmission.load(std::memory_order_acquire));
    if (forward + total > uint64_t(target) * 2 + credit) return CaptureRepairResult::bufferBudget;
    for (uint32_t i = 0; i < gapFrames; ++i)
        if (!std::isfinite(gap[0][i]) || !std::isfinite(gap[1][i])) return CaptureRepairResult::invalidData;
    for (uint32_t i = 0; i < packetFrames; ++i)
        if (!std::isfinite(packet[0][i]) || !std::isfinite(packet[1][i])) return CaptureRepairResult::invalidData;
    if (fault(status.load(std::memory_order_acquire))) return CaptureRepairResult::faulted;
    if (publicationTracking)
    {
        // All admission/finite checks already passed. Bracket only this accepted
        // repair's copy and exact release-head publication; no callback allocation.
        invalidateDriverSource();
        publicationRepairSequence.fetch_add(1, std::memory_order_acq_rel);
    }
    for (uint32_t i = 0; i < gapFrames; ++i)
    {
        const auto index = size_t((writeHead + i) & mask);
        left[index] = gap[0][i]; right[index] = gap[1][i];
    }
    for (uint32_t i = 0; i < packetFrames; ++i)
    {
        const auto index = size_t((writeHead + gapFrames + i) & mask);
        left[index] = packet[0][i]; right[index] = packet[1][i];
    }
    writeHead += total;
    if (idleRecoveryBudget) uncleanIdleInputEnd.store(writeHead, std::memory_order_release);
    if (silentRetargetEnabled) silentRetargetDirtyEnd.store(writeHead, std::memory_order_release);
    pushedCount.fetch_add(total, std::memory_order_relaxed);
    publishedHead.store(writeHead, std::memory_order_release);
    if (publicationTracking)
    {
        publicationRepairSequence.fetch_add(1, std::memory_order_release);
    }
    return CaptureRepairResult::accepted;
}
bool ClockBridge::requestSilentRetarget(uint32_t frames) noexcept
{
    if (status.load(std::memory_order_acquire) != Status::running || !silentRetargetEnabled
        || frames > target || frames % silentRetargetQuantum != 0
        || frames < minimumTrackingTarget(inputRate, outputRate, silentRetargetQuantum)
        || silentRetargetTicket == UINT32_MAX || silentRetargetCommand.load(std::memory_order_acquire)) return false;
    const auto live = liveTargetFrames();
    const auto change = frames > live ? frames - live : live - frames;
    if (!change || change > maxPush) return false;
    uint64_t empty = 0;
    const auto command = (uint64_t(++silentRetargetTicket) << 32) | (uint64_t(frames) << 1);
    return silentRetargetCommand.compare_exchange_strong(empty, command, std::memory_order_release, std::memory_order_relaxed);
}

void ClockBridge::cancelSilentRetarget() noexcept
{
    auto command = silentRetargetCommand.load(std::memory_order_acquire);
    if (command && !(command & 1))
        silentRetargetCommand.compare_exchange_strong(command, 0, std::memory_order_acq_rel);
}

uint32_t ClockBridge::liveTargetFrames() const noexcept
{
    return silentRetargetTarget.load(std::memory_order_acquire);
}

bool ClockBridge::silentRetargetPending() const noexcept
{
    return status.load(std::memory_order_acquire) == Status::running
        && silentRetargetCommand.load(std::memory_order_acquire) != 0;
}

void ClockBridge::commitSilentRetarget(uint32_t frames) noexcept
{
    // Let the inventory filter track the changed fill. Keep the clock fits,
    // rate slew, fractional phase, and capture repair admission intact.
    publicationInventoryInitialized = false;
    publicationGuardSide = 0;
    silentRetargetTarget.store(frames, std::memory_order_release);
    silentRetargetCommand.store(0, std::memory_order_release);
}

uint32_t ClockBridge::serviceSilentRetarget(float* const data[2], uint32_t count, uint64_t head, double& available,
                                          bool clean, SourceObservation* observation) noexcept
{
    auto command = silentRetargetCommand.load(std::memory_order_acquire);
    if (!command) return 0;
    const auto requested = uint32_t(command) >> 1;
    if (!silentRetargetRemaining)
    {
        if (!clean || count != silentRetargetQuantum) return 0;
        const auto live = liveTargetFrames();
        const uint32_t trim = requested < live ? live - requested : 0;
        const auto history = uint32_t(filterLookahead - 1);
        const auto first = cursor - history;
        const auto end = cursor + trim + uint32_t(filterLookahead) + 1;
        if (first < silentRetargetDirtyEnd.load(std::memory_order_acquire) || end > head) return 0;
        uint32_t holdOutputFrames = 0;
        if (trim)
        {
            // Prove the next full output block fits in native input frames.
            const auto next = uint64_t(std::ceil(fraction + count * nominalRatio * 1.0005));
            if (end + next > head || available < double(trim + requested)) return 0;
        }
        else
        {
            // The target is in input frames, while the hold runs on the
            // output clock. Round its nominal duration to the nearest frame.
            const auto inputHz = uint64_t(inputRate);
            const auto duration = uint64_t(requested - live) * uint64_t(outputRate);
            holdOutputFrames = uint32_t((duration + inputHz / 2) / inputHz);
            if (!holdOutputFrames) return 0;
            const auto addedInput = uint64_t(std::ceil(holdOutputFrames * nominalRatio * 1.0005));
            if (head - first + addedInput + maxPush > capacity) return 0;
        }
        for (auto frame = first; frame < end; ++frame)
        {
            const auto index = size_t(frame & mask);
            if (!digitalSilence(left[index], right[index])) return 0;
        }
        if (first < silentRetargetDirtyEnd.load(std::memory_order_acquire)
            || !silentRetargetCommand.compare_exchange_strong(command, command | 1, std::memory_order_acq_rel)) return 0;
        if (trim)
        {
            cursor += trim;
            available -= trim;
            silentRetargetTrimmed.fetch_add(trim, std::memory_order_relaxed);
            if (observation)
            {
                observation->cursorBefore = cursor;
                observation->retargetTrimmedInputFrames = trim;
            }
            commitSilentRetarget(requested);
            return 0;
        }
        silentRetargetRemaining = holdOutputFrames;
    }

    // Retain the proven zero FIR window at the same cursor. If a caller
    // changes callback size, only this prefix belongs to the refill.
    const auto held = std::min(count, silentRetargetRemaining);
    silence(data, held);
    lastInput[0] = lastInput[1] = 0;
    occupancySnapshot.store(available, std::memory_order_relaxed);
    silentRetargetInserted.fetch_add(held, std::memory_order_relaxed);
    if (observation)
    {
        observation->intentionalRetargetSilence = true;
        observation->intentionalRetargetSilenceFrames = held;
    }
    silentRetargetRemaining -= held;
    if (!silentRetargetRemaining)
    {
        // Capture advanced while this hold omitted source-backed output
        // observations. Start a fresh fit without changing the admitted rate.
        resetPublicationWindow();
        commitSilentRetarget(requested);
    }
    return held;
}

bool ClockBridge::render(float* const data[2], uint32_t count, SourceObservation* observation) noexcept
{
    return renderImpl(data, count, observation, true);
}

bool ClockBridge::renderImpl(float* const data[2], uint32_t count, SourceObservation* observation, bool allowRetarget) noexcept
{
    const auto currentStatus = status.load(std::memory_order_acquire);
    if (observation)
    {
        *observation = {};
        observation->called = true; observation->requestedFrames = count;
        observation->statusBefore = currentStatus;
        observation->cursorBefore = cursor; observation->fractionBefore = fraction;
        observation->correctionPpmBefore = currentCorrection * 1e6;
        observation->nominalRatio = nominalRatio;
    }
    auto finish = [&](bool succeeded, bool sourceBacked = false, bool syntheticRecovery = false) noexcept
    {
        if (observation)
        {
            observation->callSucceeded = succeeded; observation->sourceBacked = sourceBacked;
            observation->syntheticRecovery = syntheticRecovery;
            observation->cursorAfter = cursor; observation->fractionAfter = fraction;
            observation->correctionPpmAfter = currentCorrection * 1e6;
            observation->statusAfter = status.load(std::memory_order_relaxed);
        }
        return succeeded;
    };
    if (fault(currentStatus)) { revokeDriverPrior(); silence(data,count); return finish(false); }
    if (!data || !data[0] || !data[1] || count > 65536)
    { revokeDriverPrior(); status.store(Status::invalidCall,std::memory_order_release); return finish(false); }
    if (count == 0) return finish(true);
    const auto cadence = (retainStartupReserve || experimentalClockRate) ? captureCadence.load(std::memory_order_acquire) : 0;
    const auto repairBeforeHead = publicationTracking ? publicationRepairSequence.load(std::memory_order_acquire) : 0;
    const auto head = publishedHead.load(std::memory_order_acquire);
    const auto repairAfterHead = publicationTracking ? publicationRepairSequence.load(std::memory_order_acquire) : 0;
    const bool stablePublication = !(repairBeforeHead & 1) && repairBeforeHead == repairAfterHead
        && repairBeforeHead == publicationSeenRepairSequence;
    const auto firstSource = cursor - uint32_t(filterLookahead - 1);
    // Even after the publisher finishes a repair, its samples can still be queued.
    const auto cleanIdleWindow = [&] {
        return stablePublication && firstSource >= uncleanIdleInputEnd.load(std::memory_order_acquire);
    };
    const auto invalidateIdleProof = [&] {
        sourceSilentFrames = resumedProgrammeFrames = 0;
        idleRearmBlocked |= idleBudgetUsed != 0;
        idleTrimCredit = 0;
    };
    if (idleRecoveryBudget && !cleanIdleWindow()) invalidateIdleProof();
    if (publicationTracking && !stablePublication)
    {
        revokeDriverPrior(); initialAcquisition = InitialAcquisition::finished; resetDriverRender();
    }
    if (observation) { observation->headAcquired = true; observation->acquiredHead = head; }
    double available = double(head - cursor) - fraction;
    if (allowRetarget && silentRetargetEnabled && currentStatus == Status::running)
    {
        const bool clean = stablePublication && startupFrames >= uint64_t(std::ceil(outputRate * .5))
            && !recovering.load(std::memory_order_relaxed) && !fadeInRemaining;
        const auto held = serviceSilentRetarget(data, count, head, available, clean, observation);
        if (held == count) return finish(!fault(status.load(std::memory_order_acquire)));
        if (held)
        {
            // Only a committed refill can reach here. Its suffix consumes the
            // original programme cursor and cannot accept a second retarget.
            float* suffix[]{data[0] + held, data[1] + held};
            SourceObservation suffixObservation;
            const bool rendered = renderImpl(suffix, count - held, observation ? &suffixObservation : nullptr, false);
            return finish(rendered, false, suffixObservation.syntheticRecovery);
        }
    }
    if (currentStatus == Status::priming && startupTrimStep && available >= target && stablePublication
        && startupAdmission.load(std::memory_order_acquire) == 0
        && double(target) >= std::ceil(count * nominalRatio * 1.0005) + filterLookahead + 1)
    {
        // Only shorten excess prefill on the common nominal input/output grid.
        // Retain the original sinc phase and require a zero guard beyond the cut
        // so no sample with signal in its FIR support can be skipped.
        const auto excess = uint32_t(std::min(available - target, double(maxPush)));
        const auto trim = (excess / startupTrimStep) * startupTrimStep;
        if (trim)
        {
            const auto end = cursor + trim + uint32_t(filterLookahead);
            auto position = cursor; // Negative history was zeroed in prepare().
            for (; position < end; ++position)
            {
                const auto index = size_t(position & mask);
                // Inspect the bits directly so DAZ cannot turn a subnormal
                // sample into digital silence for this admission decision.
                if (!digitalSilence(left[index], right[index]))
                    break;
            }
            // A cue inside the excess can still leave a removable zero prefix.
            // Round down after reserving the complete far-side FIR guard.
            const auto zeroPrefix = uint32_t(position - cursor);
            const auto guard = uint32_t(filterLookahead);
            if (zeroPrefix > guard)
            {
                const auto confirmedTrim = ((zeroPrefix - guard) / startupTrimStep) * startupTrimStep;
                cursor += confirmedTrim;
                available -= confirmedTrim;
                if (observation) observation->cursorBefore = cursor;
                startupTrimmedCount.store(confirmedTrim, std::memory_order_relaxed);
            }
        }
    }
    if (idleTrimCredit && sourceSilentFrames == silenceProofFrames)
    {
        // Keep the configured reserve after the next complete callback, even
        // at the maximum correction. No fractional phase or DSP time is cut.
        const auto nominalInput = count * nominalRatio;
        const double excess = available - target - std::ceil(nominalInput * 1.0005);
        const auto remaining = idleTrimCredit / uint32_t(outputRate);
        const auto trim = uint32_t(std::min({double(remaining), std::ceil(nominalInput), std::max(0.0, excess)}));
        if (trim)
        {
            const auto first = cursor - uint32_t(filterLookahead - 1);
            const auto guardEnd = cursor + uint32_t(filterLookahead) + 1;
            const auto end = guardEnd + trim;
            auto position = first;
            for (; position < end; ++position)
                if (!digitalSilence(left[size_t(position & mask)], right[size_t(position & mask)])) break;
            // The removed prefix and both FIR windows must be digital zero.
            // A following onset limits the cut without blocking a safe prefix.
            if (position > guardEnd)
            {
                const auto confirmedTrim = uint32_t(position - guardEnd);
                cursor += confirmedTrim; available -= confirmedTrim;
                idleTrimCredit -= uint64_t(confirmedTrim) * uint32_t(outputRate);
                idleTrimmedCount.fetch_add(confirmedTrim, std::memory_order_relaxed);
            }
        }
    }
    occupancySnapshot.store(available,std::memory_order_relaxed);
    if (currentStatus == Status::priming && available < target)
    { silence(data,count); return finish(false); }
    const double dt = count / outputRate;
    if (publicationTracking)
    {
        renderDriverProgressAge += dt;
        if (renderDriverProgressAge > .1 && renderDriverWindow.samples)
        {
            renderDriverWindow = {}; driverPair = {}; ++renderDriverEpoch; renderDriverHasProgress = false;
            if (initialAcquisition == InitialAcquisition::acquiring) initialAcquisition = InitialAcquisition::finished;
        }
    }
    // A synthetic shortage block must not integrate a fabricated occupancy
    // observation. Commit controller state only after source preflight succeeds.
    double nextFilteredError = filteredError, nextIntegral = integral, nextCorrection = currentCorrection;
    double nextGuardFilter = guardFilter, nextGuardIntegral = guardIntegral;
    double nextPublicationInventory = publicationInventoryFiltered, nextPublicationTrim = 0;
    auto nextDriverPair = driverPair;

    int nextGuardSide = guardSide;
    uint32_t nextRatePath = experimentalClockRate ? 2u : 0u;
    uint32_t nextFallback = experimentalClockRate ? (driftCorrection ? 1u : 3u) : 0u;
    uint32_t nextReadinessFailure = 0;
    double nextCapturePpm = 0, nextRenderPpm = 0;
    bool selectedFreshDriver = false, selectedCaptureCoherent = false;
    uint64_t selectedSourceEpoch = 0;
    double selectedDriverRelative = 0;
    if (driftCorrection)
    {
        if (publicationTracking)
        {
            // Driver chronology supplies rate only when fresh and matched; the
            // existing publication estimator remains the unavailable fallback.
            // The stopping inventory bounds CLOCK MISMATCH only, not arbitrary
            // withheld nominal input. Whole-block source preflight remains below.
            constexpr double limit = .0005, slew = 50e-6;
            const auto trackingTarget = silentRetargetEnabled ? liveTargetFrames() : target;
            const double detection = .001 * count * nominalRatio + 1;
            const double lowerLoss = inputRate * (currentCorrection + limit) * (currentCorrection + limit) / (2 * slew);
            const double upperLoss = inputRate * (limit - currentCorrection) * (limit - currentCorrection) / (2 * slew);
            const double lower = std::max(double(filterLookahead), trackingTarget * .5) + lowerLoss + detection;
            const double upper = double(capacity) - (filterLookahead - 1) - maxPush - upperLoss - detection;
            const double projected = available - count * nominalRatio * (1 + currentCorrection);
            // True acquired-head/current-ratio projection, never zero-started fill.
            // Prepare/priming/failed preflight add no fictitious low-pass time.
            nextPublicationInventory = publicationInventoryInitialized
                ? publicationInventoryFiltered + (1 - std::exp(-dt / .25)) * (projected - publicationInventoryFiltered)
                : projected;
            const double bandLow = trackingTarget * .75, bandHigh = trackingTarget * 1.25;
            const double distance = nextPublicationInventory < bandLow ? nextPublicationInventory - bandLow
                : nextPublicationInventory > bandHigh ? nextPublicationInventory - bandHigh : 0;
            nextPublicationTrim = std::clamp(distance / inputRate / 60.0, -5e-6, 5e-6);

            int side = publicationGuardSide;
            if (side < 0 && projected >= std::max(double(trackingTarget), lower) + filterLookahead) side = 0;
            if (side > 0 && projected <= std::min(double(trackingTarget), upper) - filterLookahead) side = 0;
            if (!side && projected < lower) side = -1;
            if (!side && projected > upper) side = 1;
            // An infeasible corridor holds rate and retains original hard preflight;
            // it cannot obtain a PASS by silently restoring the legacy controller.
            if (lower >= upper) { side = 0; }
            double driverRelative = 0;
            bool initialNominal = false;
            const bool useDriver = driverAuthority(nextDriverPair, nextReadinessFailure,
                nextCapturePpm, nextRenderPpm, driverRelative, initialNominal, selectedCaptureCoherent, selectedSourceEpoch);
            const bool usePrior = selectDriverPrior(useDriver, selectedCaptureCoherent, dt);
            selectedFreshDriver = useDriver; selectedDriverRelative = driverRelative;
            if (usePrior)
            {
                // Truthful aged basis: these are the last committed pair rates,
                // not the currently missing/reset endpoint's fresh observations.
                nextCapturePpm = (retainedDriverPair.captureRate / inputRate - 1) * 1e6;
                nextRenderPpm = (retainedDriverPair.renderRate / outputRate - 1) * 1e6;
            }
            const double rateEstimate = useDriver ? driverRelative : usePrior ? retainedDriverRelative
                : initialNominal ? 0 : publicationEstimate;
            double desired = stablePublication ? rateEstimate + nextPublicationTrim : currentCorrection;
            if (lower < upper && side) desired = side * limit;
            if (lower >= upper) desired = currentCorrection;
            const double step = slew * dt;
            nextCorrection += std::clamp(std::clamp(desired, -limit, limit) - currentCorrection, -step, step);
            nextGuardSide = side;
            nextRatePath = useDriver ? 4u : usePrior ? 6u : initialNominal ? 5u : 3u;
            nextFallback = useDriver || usePrior || initialNominal ? 0u : 1u;
        }
        else
        {
            bool useDeviceRate = false;
            double ff = 0, lower = 0, upper = 0;
            if (experimentalClockRate)
            {
                const auto sequence = captureClockSequence.load(std::memory_order_acquire);
                const double captureRate = captureRateHz.load(std::memory_order_acquire);
                const auto captureQpc = capturePublishedQpc.load(std::memory_order_acquire);
                const bool coherent = !(sequence & 1) && sequence == captureClockSequence.load(std::memory_order_acquire);
                ff = captureRate > 0 && renderRateHz > 0 ? captureRate / renderRateHz / nominalRatio - 1 : 0;
                const double packet = uint32_t(cadence);
                const double quantum = count * nominalRatio;
                const double center = target + startupReference;
                const double halfWidth = .5 * packet + quantum;
                lower = center - halfWidth;
                upper = center + halfWidth;
                // Necessary exclusion only. TODO: establish actual slew/filter/PI
                // stopping bound; 96 frames at48k is NOT a stopping proof.
                const double minimumRoom = inputRate * (96.0 / 48000.0) + quantum;
                const double preflightFloor = double(filterLookahead) + quantum * 1.0005;
                const bool corridorRoom = packet > 0 && uint32_t(cadence >> 32) >= 2
                    && lower - preflightFloor >= minimumRoom
                    && double(capacity - filterLookahead) - upper >= minimumRoom;
                const auto referenceAdmission = startupAdmission.load(std::memory_order_acquire);
                const bool ready = coherent && captureRate > 0 && renderRateHz > 0 && captureQpc
                    && renderObservedQpc >= captureQpc && renderObservedQpc - captureQpc <= 1000000
                    && renderObservedQpc >= renderLastQpc && renderObservedQpc - renderLastQpc <= 1000000
                    && std::abs(ff) <= .0005 && (referenceAdmission >> 32) == 1;
                // Observation only: preserve every existing threshold and ready
                // decision. Render-owned values are copied here, never read by the
                // status thread. Incoherent capture ppm is explicitly unusable.
                nextReadinessFailure = ((!captureQpc || !(captureRate > 0)) ? 1u : 0u)
                    | (!(renderRateHz > 0) ? 2u : 0u)
                    | (!coherent ? 4u : 0u)
                    | (captureQpc && renderObservedQpc < captureQpc ? 8u : 0u)
                    | (captureQpc && renderObservedQpc >= captureQpc && renderObservedQpc - captureQpc > 1000000 ? 16u : 0u)
                    | (renderObservedQpc < renderLastQpc || (renderObservedQpc >= renderLastQpc && renderObservedQpc - renderLastQpc > 1000000) ? 32u : 0u)
                    | (std::abs(ff) > .0005 ? 64u : 0u)
                    | ((referenceAdmission >> 32) != 1 ? 128u : 0u);
                nextCapturePpm = captureRate > 0 ? (captureRate / inputRate - 1) * 1e6 : 0;
                nextRenderPpm = renderRateHz > 0 ? (renderRateHz / outputRate - 1) * 1e6 : 0;
                useDeviceRate = ready && corridorRoom;
                if (ready && !corridorRoom) nextFallback = 2;
            }
            if (useDeviceRate)
            {
                nextRatePath = 1; nextFallback = 0;
                nextFilteredError = nextIntegral = 0;
                const double projected = available - count * nominalRatio;
                const double distance = projected < lower ? projected - lower : projected > upper ? projected - upper : 0;
                nextGuardSide = distance < 0 ? -1 : distance > 0 ? 1 : 0;
                if (!nextGuardSide || nextGuardSide != guardSide) nextGuardFilter = nextGuardIntegral = 0;
                const double guardError = distance / inputRate;
                if (nextGuardSide) nextGuardFilter += (1 - std::exp(-dt / .25)) * (guardError - nextGuardFilter);
                const double proposedIntegral = std::clamp(nextGuardIntegral + .025 * nextGuardFilter * dt, -.0005, .0005);
                const double requested = ff + .25 * nextGuardFilter + proposedIntegral;
                const double step = 50e-6 * dt;
                const double reachable = std::clamp(std::clamp(requested, -.0005, .0005), currentCorrection - step, currentCorrection + step);
                if (!((requested > reachable && nextGuardFilter > 0) || (requested < reachable && nextGuardFilter < 0))) nextGuardIntegral = proposedIntegral;
                const double desired = std::clamp(ff + .25 * nextGuardFilter + nextGuardIntegral, -.0005, .0005);
                nextCorrection += std::clamp(desired - currentCorrection, -step, step);
            }
            else
            {
                nextGuardFilter = nextGuardIntegral = 0; nextGuardSide = 0;
            // Measure the projected end-of-callback fill. An exact-rate producer that
            // publishes one callback's input before render therefore has zero error.
            const double errorSeconds = (available - count * nominalRatio - target - startupReference) / inputRate;
            nextFilteredError += (1-std::exp(-dt/.25)) * (errorSeconds-nextFilteredError);
            const double proposedIntegral = std::clamp(integral + .025 * nextFilteredError * dt,-.0005,.0005);
            const double requested = .25 * nextFilteredError + proposedIntegral;
            const double step = 50e-6 * dt; // At most 50 ppm / second, never drop/duplicate a frame.
            const double reachable = std::clamp(std::clamp(requested,-.0005,.0005),currentCorrection-step,currentCorrection+step);
            // Freeze only integration that pushes farther into amplitude or slew saturation.
            // Opposing error remains free to unwind the integral.
            if (!((requested > reachable && nextFilteredError > 0)
                || (requested < reachable && nextFilteredError < 0))) nextIntegral = proposedIntegral;
            const double desired = std::clamp(.25 * nextFilteredError + nextIntegral,-.0005,.0005);
            nextCorrection += std::clamp(desired-currentCorrection,-step,step);
            }
        }
    }
    const double ratio = nominalRatio * (1+nextCorrection);
    // Preflight the whole block so a shortage cannot produce a partial block.
    const auto lastCenter = cursor + (uint64_t)std::floor(fraction + (count-1)*ratio);
    if (lastCenter + filterLookahead >= head)
    {
        invalidateStartupObservation();
        if (publicationTracking)
        { revokeDriverPrior(); initialAcquisition = InitialAcquisition::finished; resetPublicationWindow(); resetDriverRender(); }
        underflowCount.fetch_add(1,std::memory_order_relaxed);
        resumedProgrammeFrames = 0;
        const auto programmeUsed = programmeInsertedCount.load(std::memory_order_relaxed);
        const bool silenceConfirmed = idleRecoveryBudget && sourceSilentFrames == silenceProofFrames;
        const bool idleRepair = silenceConfirmed && idleBudgetUsed + count <= idleRecoveryBudget;
        if (currentStatus == Status::running && (idleRepair || programmeUsed + count <= recoveryBudget))
        {
            if (!recovering.load(std::memory_order_relaxed))
            { recoveryCount.fetch_add(1,std::memory_order_relaxed); fadeOutPosition = 0; }
            recovering.store(true, std::memory_order_relaxed);
            if (idleRepair)
            {
                idleBudgetUsed += count;
                idleInsertedCount.fetch_add(count, std::memory_order_relaxed);
                // Accumulate before division so fractional input frames carry
                // across callbacks. Trim at most the floor of this exact time.
                idleTrimCredit += uint64_t(count) * uint32_t(inputRate);
            }
            else
            {
                idleRearmBlocked |= idleBudgetUsed != 0;
                idleTrimCredit = 0;
                programmeInsertedCount.fetch_add(count, std::memory_order_relaxed);
            }
            fadeInRemaining = silenceConfirmed ? 0 : 64;
            for (uint32_t n = 0; n < count; ++n)
            {
                const float gain = fadeOutPosition < 64 ? float(63 - fadeOutPosition++) / 64.0f : 0.0f;
                for (int c = 0; c < 2; ++c) data[c][n] = lastInput[c] * gain;
            }
            // Preserve source cursor/fraction/history/tail and controller. The
            // worker still processes this block so DSP tails follow wall time.
            if (fault(status.load(std::memory_order_acquire))) { silence(data,count); return finish(false, false, true); }
            return finish(true, false, true);
        }
        auto expectedStatus = currentStatus;
        status.compare_exchange_strong(expectedStatus,Status::underrun,std::memory_order_acq_rel);
        silence(data,count); return finish(false);
    }
    auto expected = Status::priming;
    status.compare_exchange_strong(expected,Status::running,std::memory_order_acq_rel);
    if (fault(status.load(std::memory_order_acquire))) { revokeDriverPrior(); silence(data,count); return finish(false); }
    // Observe only successful source-backed quanta; priming and recovery silence
    // never enter the mean. This does not participate in controller arithmetic.
    const auto startupLimit = uint64_t(std::ceil(outputRate * .5));
    if (startupFrames < startupLimit)
    {
        if (!startupFrames) startupInitialSnapshot.store(available, std::memory_order_relaxed);
        const auto observed = std::min<uint64_t>(count, startupLimit - startupFrames);
        startupErrorWeighted += (available - count * nominalRatio - target) * double(observed);
        startupFrames += observed;
        startupMeanSnapshot.store(startupErrorWeighted / double(startupFrames), std::memory_order_relaxed);
        startupFramesSnapshot.store(startupFrames, std::memory_order_relaxed);
        const double postFill = available - count * nominalRatio;
        startupMinimumFill = std::min(startupMinimumFill, postFill);
        startupMaximumFill = std::max(startupMaximumFill, postFill);
        startupQuantum = std::max(startupQuantum, count);
        if (startupFrames == startupLimit && !startupReferenceDecided)
        {
            startupReferenceDecided = true;
            const double reference = startupErrorWeighted / double(startupFrames);
            const double bound = double(startupQuantum) * nominalRatio;
            const bool eligible = driftCorrection && std::abs(reference) <= bound
                && target + reference >= 4 * filterLookahead
                && startupMinimumFill >= filterLookahead + std::ceil(bound * 1.0005)
                && startupMaximumFill - startupMinimumFill <= 2 * bound;
            // Seal reference admission and its fixed credit together. A repair
            // racing this seal either invalidates acquisition or sees valid credit.
            const uint64_t credit = eligible ? uint32_t(std::floor(std::max(0.0, reference))) : 0;
            const uint64_t sealed = (uint64_t(eligible ? 1 : 2) << 32) | credit;
            uint64_t observing = 0;
            if (startupAdmission.compare_exchange_strong(observing, sealed, std::memory_order_acq_rel) && eligible)
            {
                startupReference = reference;
                // Rebase the zero-initialized low-pass history into the admitted
                // reference coordinate. Use complete successful quanta, including
                // this call; the diagnostic startup window may clip its last one.
                const auto successfulFrames = renderedCount.load(std::memory_order_relaxed) + count;
                nextFilteredError -= (reference / inputRate)
                    * (1 - std::exp(-(double(successfulFrames) / outputRate) / .25));
                startupReferenceSnapshot.store(reference, std::memory_order_relaxed);
                startupReferenceModeSnapshot.store(1, std::memory_order_relaxed);
            }
        }
    }
    // Optional delayed acquisition is independent of the original window. It
    // starts only after two successful equal-size packets AFTER real rendering
    // began; aggregate priming PCM remains queued, but supplies no packet size.
    // Original eligible admission above always wins, even with unstable packet
    // sizes. Retain the existing PI/filter memory and successful-source preflight.
    if ((retainStartupReserve || experimentalClockRate) && !reserveReferenceDecided && uint32_t(cadence >> 32) >= 2
        && reserveAdmission.load(std::memory_order_acquire) == 0)
    {
        const auto admission = startupAdmission.load(std::memory_order_acquire);
        if ((admission >> 32) == 1 || (admission >> 32) == 3) reserveReferenceDecided = true;
        else
        {
            const auto observed = std::min<uint64_t>(count, startupLimit - reserveFrames);
            const double postFill = available - count * nominalRatio;
            reserveErrorWeighted += (postFill - target) * double(observed);
            reserveFrames += observed;
            reserveMinimumFill = std::min(reserveMinimumFill, postFill);
            reserveMaximumFill = std::max(reserveMaximumFill, postFill);
            reserveFramesSnapshot.store(reserveFrames, std::memory_order_relaxed);
            reserveMeanSnapshot.store(reserveErrorWeighted / double(reserveFrames), std::memory_order_relaxed);
            reserveMinimumSnapshot.store(reserveMinimumFill, std::memory_order_relaxed);
            if (reserveFrames == startupLimit && startupReferenceDecided)
            {
                reserveReferenceDecided = true;
                const double reference = reserveErrorWeighted / double(reserveFrames);
                const double packet = uint32_t(cadence);
                const double bound = experimentalClockRate ? double(std::min(target, 1024u))
                    : std::min(packet, inputRate * .010);
                const bool eligible = driftCorrection && bound > 0 && std::abs(reference) <= bound
                    && target + reference >= 4 * filterLookahead
                    && reserveMinimumFill >= filterLookahead + std::ceil(packet * 1.0005)
                    && reserveMaximumFill - reserveMinimumFill <= 2 * packet;
                uint64_t observing = 0;
                // Record why the unchanged guard declined this window. No
                // diagnostic is read by the controller or admission arithmetic.
                const uint32_t exclusion = eligible ? 0u
                    : ((!driftCorrection || bound <= 0 || std::abs(reference) > bound ? 1u : 0u)
                    | (target + reference < 4 * filterLookahead ? 2u : 0u)
                    | (reserveMinimumFill < filterLookahead + std::ceil(packet * 1.0005) ? 4u : 0u)
                    | (reserveMaximumFill - reserveMinimumFill > 2 * packet ? 8u : 0u));
                const uint64_t reserved = (uint64_t(eligible ? 1 : 2) << 32) | exclusion;
                if (reserveAdmission.compare_exchange_strong(observing, reserved, std::memory_order_acq_rel) && eligible)
                {
                    const uint64_t credit = uint32_t(std::floor(std::max(0.0, reference)));
                    uint64_t rejected = uint64_t(2) << 32;
                    if (startupAdmission.compare_exchange_strong(rejected, (uint64_t(1) << 32) | credit, std::memory_order_acq_rel))
                    {
                        startupReference = reference;
                        startupReferenceSnapshot.store(reference, std::memory_order_relaxed);
                        startupReferenceModeSnapshot.store(experimentalClockRate ? 3u : 2u, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    if (publicationTracking)
    {
        publicationInventoryFiltered = nextPublicationInventory;
        publicationInventoryInitialized = true;
        publicationGuardSide = nextGuardSide;
        driverPair = nextDriverPair;
    }
    guardFilter = nextGuardFilter; guardIntegral = nextGuardIntegral; guardSide = nextGuardSide;
    clockRatePathSnapshot.store(nextRatePath, std::memory_order_relaxed);
    clockRateFallbackSnapshot.store(nextFallback, std::memory_order_relaxed);
    clockReadinessFailureSnapshot.store(nextReadinessFailure, std::memory_order_relaxed);
    clockCapturePpmSnapshot.store(nextCapturePpm, std::memory_order_relaxed);
    clockRenderPpmSnapshot.store(nextRenderPpm, std::memory_order_relaxed);
    filteredError = nextFilteredError; integral = nextIntegral; currentCorrection = nextCorrection;
    recovering.store(false, std::memory_order_relaxed);
    for (uint32_t n = 0; n < count; ++n)
    {
        const double phasePosition = fraction * phases;
        const auto phase = (size_t)phasePosition;
        const double blend = phasePosition-phase;
        const double* a = coefficients.data()+phase*filterTaps;
        const double* b = a+filterTaps;
        const auto first = size_t((cursor - (filterLookahead - 1)) & mask);
        const int contiguous = std::min(filterTaps, int(capacity - first));
        const auto* leftStart = left.data() + first;
        const auto* rightStart = right.data() + first;
#if defined(_M_X64) || defined(__x86_64__)
        if (n + 1 < count && !fadeInRemaining && contiguous == filterTaps)
        {
            double nextFraction = fraction + ratio;
            const auto nextWhole = uint64_t(nextFraction);
            const auto nextCursor = cursor + nextWhole;
            nextFraction -= nextWhole;
            const auto second = size_t((nextCursor - (filterLookahead - 1)) & mask);
            if (capacity - second >= size_t(filterTaps))
            {
                const double nextPhasePosition = nextFraction * phases;
                const auto nextPhase = size_t(nextPhasePosition);
                accumulateStereoPair(data, n, leftStart, rightStart, left.data() + second, right.data() + second,
                    a, coefficients.data() + nextPhase * filterTaps, filterTaps, blend, nextPhasePosition - nextPhase);
                // Apply the second frame's cursor increment independently so
                // fractional rounding matches two ordinary iterations.
                fraction = nextFraction + ratio;
                const auto whole = uint64_t(fraction);
                cursor = nextCursor + whole;
                fraction -= whole;
                ++n;
                continue;
            }
        }
#endif
        // Split the ring window at its wrap. Keep the same weight and
        // accumulation order across both spans.
#if defined(_M_X64) || defined(__x86_64__)
        auto stereo = accumulateStereoSpan(_mm_setzero_pd(), leftStart, rightStart, a, b, contiguous, blend);
        if (contiguous < filterTaps)
            stereo = accumulateStereoSpan(stereo, left.data(), right.data(), a + contiguous, b + contiguous,
                                          filterTaps - contiguous, blend);
        const auto stereoFloat = _mm_cvtpd_ps(stereo);
        data[0][n] = _mm_cvtss_f32(stereoFloat);
        data[1][n] = _mm_cvtss_f32(_mm_shuffle_ps(stereoFloat, stereoFloat, _MM_SHUFFLE(1, 1, 1, 1)));
#else
        double l = 0, r = 0;
        for (int tap = 0; tap < contiguous; ++tap)
        {
            const double weight = a[tap] + blend*(b[tap]-a[tap]);
            l += weight*leftStart[tap]; r += weight*rightStart[tap];
        }
        for (int tap = contiguous; tap < filterTaps; ++tap)
        {
            const double weight = a[tap] + blend*(b[tap]-a[tap]);
            const int index = tap - contiguous;
            l += weight*left[index]; r += weight*right[index];
        }
        data[0][n]=(float)l; data[1][n]=(float)r;
#endif
        if (fadeInRemaining)
        {
            const float gain = float(65 - fadeInRemaining--) / 64.0f;
            data[0][n] *= gain; data[1][n] *= gain;
        }
        fraction += ratio; const auto whole=(uint64_t)fraction; cursor+=whole; fraction-=whole;
    }
    publishedTail.store(cursor-(filterLookahead-1),std::memory_order_release);
    occupancySnapshot.store((double)(head-cursor)-fraction,std::memory_order_relaxed);
    ppmSnapshot.store(currentCorrection*1e6,std::memory_order_relaxed);
    renderedCount.fetch_add(count,std::memory_order_relaxed);
    lastInput[0] = data[0][count-1]; lastInput[1] = data[1][count-1];
    // A concurrent producer fault must not be mistaken for successful streaming.
    if (fault(status.load(std::memory_order_acquire))) { revokeDriverPrior(); silence(data,count); return finish(false); }
    const auto repairAfterSource = publicationTracking ? publicationRepairSequence.load(std::memory_order_acquire) : 0;
    if (idleRecoveryBudget && (!cleanIdleWindow() || repairAfterSource != repairAfterHead))
        invalidateIdleProof();
    else if (idleRecoveryBudget)
    {
        const bool canRearm = idleBudgetUsed && !idleRearmBlocked && idleTrimCredit < uint32_t(outputRate);
        uint32_t programmeFrames = 0;
        for (uint32_t n = 0; n < count; ++n)
            if (!digitalSilence(data[0][n], data[1][n]))
            {
                ++programmeFrames;
                if (!canRearm) break;
            }
        if (programmeFrames == 0)
        {
            sourceSilentFrames = std::min(sourceSilentFrames + count, silenceProofFrames);
            resumedProgrammeFrames = 0;
        }
        else
        {
            sourceSilentFrames = 0;
            if (idleTrimCredit >= uint32_t(outputRate))
            {
                // Keep the exact credit for a later proven zero span. An early
                // onset still prevents this route from renewing its idle budget.
                idleRearmBlocked = true;
            }
            if (canRearm && (resumedProgrammeFrames += programmeFrames) >= silenceProofFrames)
                idleBudgetUsed = resumedProgrammeFrames = 0;
        }
    }
    if (publicationTracking)
    {
        if (!stablePublication || repairAfterSource != repairAfterHead || (repairAfterSource & 1))
        {
            revokeDriverPrior();
            resetPublicationWindow();
            initialAcquisition = InitialAcquisition::finished;
            resetDriverRender();
            if (!(repairAfterSource & 1)) publicationSeenRepairSequence = repairAfterSource;
        }
        else
        {
            observePublication(head, count);
            // Only this completed source-backed success can establish a prior.
            // SC epoch/sequence read is bounded, with no producer-owned reads.
            const auto sourceSequence = driverCaptureSequence.load();
            const auto sourceEpoch = driverCaptureSourceEpoch.load();
            const bool coherent = !(sourceSequence & 1) && sourceSequence == driverCaptureSequence.load();
            if (coherent && retainedDriverPair.valid && sourceEpoch != retainedDriverPair.sourceEpoch) revokeDriverPrior();
            if (selectedFreshDriver && selectedCaptureCoherent && coherent && sourceEpoch == selectedSourceEpoch)
                commitDriverPrior(nextDriverPair, selectedDriverRelative);
        }
    }
    return finish(true, true);
}
void ClockBridge::resetPublicationWindow() noexcept
{
    publicationWeight = publicationMeanX = publicationMeanY = 0;
    publicationM2X = publicationCovXY = 0; publicationOriginHead = 0;
    publicationSamples = publicationFrames = 0;
    // Hold the admitted estimate and applied correction; no integral reset,
    // rate jump, invented source time, or reimbursement of recovery frames.
}
void ClockBridge::observePublication(uint64_t head, uint32_t frames) noexcept
{
    if (!publicationSamples) publicationOriginHead = head;
    const double weight = frames / outputRate;
    const double x = double(publicationFrames + frames) / outputRate; // Complete successful quantum END.
    const double y = double(head - publicationOriginHead);
    const double total = publicationWeight + weight;
    const double dx = x - publicationMeanX, dy = y - publicationMeanY;
    const double nextMeanX = publicationMeanX + weight * dx / total;
    const double nextMeanY = publicationMeanY + weight * dy / total;
    publicationM2X += weight * dx * (x - nextMeanX);
    publicationCovXY += weight * dx * (y - nextMeanY);
    publicationMeanX = nextMeanX; publicationMeanY = nextMeanY;
    publicationWeight = total; publicationFrames += frames; ++publicationSamples;
    if (publicationFrames >= uint64_t(std::ceil(outputRate * 8)))
    {
        // A genuinely absent clock never creates a late nominal-hold phase.
        if (initialAcquisition == InitialAcquisition::waiting) initialAcquisition = InitialAcquisition::finished;
        if (publicationM2X > 0)
        {
            const double estimate = publicationCovXY / publicationM2X / inputRate - 1;
            if (std::isfinite(estimate))
            {
                // Free intercept cancels constant count error. If residual count
                // quantization has RANGE1frame, center it in +/-0.5: weighted
                // Cauchy-Schwarz bounds slope error by0.5*sqrt(W/M2X)frames/s.
                // This is a rejection policy, not true-driver clock authority;
                // real packet publication jitter need not obey that envelope.
                const double quantTolerance = .5 * std::sqrt(publicationWeight / publicationM2X) / inputRate;
                if (std::abs(estimate) <= .0005 + quantTolerance)
                    publicationEstimate = std::clamp(estimate, -.0005, .0005);
                // Otherwise hold the admitted rate; never reset or jump.
            }
        }
        resetPublicationWindow();
    }
}
ClockBridge::Diagnostics ClockBridge::diagnostics() const noexcept
{
    const auto idleInserted = idleInsertedCount.load(std::memory_order_relaxed);
    // A cleared command publishes a completed target before this later read.
    const bool retargetPending = silentRetargetPending();
    const auto retargetTarget = liveTargetFrames();
    return { status.load(std::memory_order_acquire), occupancySnapshot.load(std::memory_order_relaxed), ppmSnapshot.load(std::memory_order_relaxed),
        underflowCount.load(std::memory_order_relaxed), overflowCount.load(std::memory_order_relaxed), pushedCount.load(std::memory_order_relaxed), renderedCount.load(std::memory_order_relaxed),
        capacity,target,filterLookahead,inputRate>0 ? target/inputRate : 0,
        recoveryCount.load(std::memory_order_relaxed), programmeInsertedCount.load(std::memory_order_relaxed) + idleInserted, recoveryBudget,
        recovering.load(std::memory_order_relaxed), startupInitialSnapshot.load(std::memory_order_relaxed),
        startupMeanSnapshot.load(std::memory_order_relaxed), startupFramesSnapshot.load(std::memory_order_relaxed),
        startupReferenceSnapshot.load(std::memory_order_relaxed), uint32_t(startupAdmission.load(std::memory_order_relaxed) >> 32),
        uint32_t(startupAdmission.load(std::memory_order_relaxed)), startupReferenceModeSnapshot.load(std::memory_order_relaxed),
        uint32_t(reserveAdmission.load(std::memory_order_relaxed)), uint32_t(captureCadence.load(std::memory_order_relaxed)),
        reserveFramesSnapshot.load(std::memory_order_relaxed), reserveMeanSnapshot.load(std::memory_order_relaxed),
        reserveMinimumSnapshot.load(std::memory_order_relaxed), experimentalClockRate,
        clockRatePathSnapshot.load(std::memory_order_relaxed), clockRateFallbackSnapshot.load(std::memory_order_relaxed),
        inputRate > 0 ? startupReferenceSnapshot.load(std::memory_order_relaxed) / inputRate : 0,
        clockReadinessFailureSnapshot.load(std::memory_order_relaxed),
        clockCapturePpmSnapshot.load(std::memory_order_relaxed), clockRenderPpmSnapshot.load(std::memory_order_relaxed),
        idleInserted, idleRecoveryBudget, idleTrimmedCount.load(std::memory_order_relaxed),
        startupTrimmedCount.load(std::memory_order_relaxed), retargetTarget, retargetPending,
        silentRetargetTrimmed.load(std::memory_order_relaxed), silentRetargetInserted.load(std::memory_order_relaxed) };
}
}
