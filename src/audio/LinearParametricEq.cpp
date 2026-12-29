#include "LinearParametricEq.h"
#include "MatrixConvolver.h"
#include "ScheduledStereoFir.h"
#include "QShelfKernel.h"
#include <algorithm>
#include <chrono>
#include <complex>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace aura
{
static_assert(std::atomic<std::size_t>::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free
    && std::atomic<bool>::is_always_lock_free && std::atomic<void*>::is_always_lock_free);
namespace
{
using Complex = std::complex<double>;
struct Cancelled {};
void cancellation(const std::atomic<bool>* stop)
{ if (stop && stop->load(std::memory_order_relaxed)) throw Cancelled{}; }
// The same bounded radix-2/cosine-window construction used by Curve EQ, with
// an analytic RBJ target instead of interpolation through GraphicEQ points.
void transform(std::vector<Complex>& data, bool inverse, const std::atomic<bool>* stop)
{
    cancellation(stop);
    const auto size = data.size();
    for (std::size_t i = 1, reversed = 0; i < size; ++i)
    {
        auto bit = size >> 1;
        for (; reversed & bit; bit >>= 1) reversed ^= bit;
        reversed ^= bit;
        if (i < reversed) std::swap(data[i], data[reversed]);
    }
    for (std::size_t width = 2; width <= size; width <<= 1)
    {
        cancellation(stop);
        const double angle = (inverse ? 2.0 : -2.0) * std::numbers::pi / double(width);
        const Complex step{std::cos(angle), std::sin(angle)};
        for (std::size_t block = 0; block < size; block += width)
        {
            Complex rotation{1, 0};
            for (std::size_t i = 0; i < width / 2; ++i)
            {
                const auto even = data[block + i], odd = data[block + i + width / 2] * rotation;
                data[block + i] = even + odd; data[block + i + width / 2] = even - odd;
                rotation *= step;
            }
        }
    }
    if (inverse) for (auto& value : data) value /= double(size);
}
struct Target
{
    std::array<EqCoefficients, 5> coefficients;
    double gain, rate;
    Target(const EqSettings& settings, double sr, bool adjustableShelfQ) : gain(std::pow(10., settings.preampDb / 20.)), rate(sr)
    {
        for (std::size_t i = 0; i < coefficients.size(); ++i)
        {
            const auto& band = settings.bands[i];
            coefficients[i] = adjustableShelfQ && band.type != EqBandType::bell
                ? QShelfKernel::coefficients({band.type == EqBandType::highShelf, band.frequencyHz, band.gainDb, band.q}, sr)
                : ParametricEqKernel::coefficients(band, sr);
        }
    }
    double magnitude(double hz) const noexcept
    {
        const auto z = std::polar(1., -2.0 * std::numbers::pi * hz / rate);
        double value = gain;
        for (const auto& c : coefficients)
            value *= std::abs((c.b0 + c.b1 * z + c.b2 * z * z) / (1.0 + c.a1 * z + c.a2 * z * z));
        return value;
    }
};
std::size_t initialBudget(double rate, bool preferShorter) noexcept
{
    std::size_t budget = 4096;
    const double seconds = (preferShorter ? 4096.0 : 16384.0) / 48000.0;
    while (budget < 131072 && double(budget) / rate < seconds) budget *= 2;
    return budget;
}
double centredResponse(const std::vector<float>& taps, std::size_t centre, double rate, double hz,
                       const std::atomic<bool>* stop)
{
    cancellation(stop);
    const auto step = std::polar(1., 2.0 * std::numbers::pi * hz / rate);
    auto rotation = step;
    double total = taps[centre];
    // The designer writes identical coefficients on either side of centre.
    // Removing the centre delay makes each mirrored pair a real cosine term.
    for (std::size_t distance = 1; distance <= centre; ++distance)
    {
        if ((distance & 4095) == 0) cancellation(stop);
        total += 2.0 * double(taps[centre - distance]) * rotation.real();
        rotation *= step;
    }
    return total;
}
}
std::size_t LinearParametricEq::minimumLatencySamples(double rate, bool preferShorter) noexcept
{
    if (!ParametricEqKernel::validRate(rate)) return 0;
    return MatrixConvolver::latencySamples + (initialBudget(rate, preferShorter) - 2) / 2;
}
namespace
{
using Design = LinearParametricEq::Design;
struct FirShape
{
    EqSettings settings;
    // A fully validated design, before its symmetric taps are rounded to float.
    std::vector<double> tapsByDistance, targetBins;
};
bool designFir(const EqSettings& settings, double rate, std::size_t fixedTaps,
               Design& result, std::string& error, const std::atomic<bool>* stop,
               bool preferShorter, bool adjustableShelfQ, FirShape* shape)
{
    result = {}; error.clear();
    if (!ParametricEqKernel::validRate(rate) || !ParametricEqKernel::validSettings(settings)
        || (adjustableShelfQ && !supportedInternalProcessingSampleRate(rate)))
    { error = "Linear-phase parametric EQ settings or sample rate are invalid."; return false; }
    const auto fixedBudget = fixedTaps ? fixedTaps + 1 : 0;
    if (fixedTaps && (fixedTaps > LinearParametricEq::maximumTaps || fixedBudget < 4096 || (fixedBudget & (fixedBudget - 1))))
    { error = "Linear-phase parametric EQ fixed FIR geometry is invalid."; return false; }
    const auto firstBudget = fixedTaps ? fixedBudget : initialBudget(rate, preferShorter);
    try
    {
        if (std::all_of(settings.bands.begin(), settings.bands.end(), [](const auto& band) { return band.gainDb == 0.0f; }))
        {
            cancellation(stop);
            const auto count = firstBudget - 1;
            Design neutral;
            neutral.groupDelaySamples = (count - 1) / 2;
            neutral.impulse.resize(count);
            const auto gain = std::pow(10., double(settings.preampDb) / 20.);
            const auto tap = float(gain);
            neutral.impulse[neutral.groupDelaySamples] = tap;
            neutral.maximumErrorDb = std::abs(20.0 * std::log10(double(tap) / gain));
            result = std::move(neutral);
            return true;
        }
        const Target target(settings, rate, adjustableShelfQ);
        for (auto budget = firstBudget;; budget *= 2)
        {
            cancellation(stop);
            const auto fftSize = budget * 2, count = budget - 1, centre = (count - 1) / 2;
            const bool reuse = shape && shape->settings.bands == settings.bands
                && shape->targetBins.size() == budget + 1 && shape->tapsByDistance.size() == centre + 1;
            const double gainRatio = reuse ? target.gain / std::pow(10., shape->settings.preampDb / 20.) : 1.0;
            std::vector<Complex> spectrum(fftSize);
            std::vector<double> targetAtBins, unroundedTaps;
            Design candidate; candidate.groupDelaySamples = centre; candidate.impulse.resize(count);
            const auto storeSymmetric = [&](std::size_t distance, double value)
            {
                const float tap = float(value);
                if (!std::isfinite(tap)) return false;
                candidate.impulse[centre - distance] = candidate.impulse[centre + distance] = tap;
                return true;
            };
            if (reuse)
            {
                for (std::size_t distance = 0; distance <= centre; ++distance)
                {
                    if ((distance & 4095) == 0) cancellation(stop);
                    if (!storeSymmetric(distance, shape->tapsByDistance[distance] * gainRatio))
                    { error = "Linear-phase parametric EQ FIR is not representable."; return false; }
                }
            }
            else
            {
                targetAtBins.resize(budget + 1);
                if (shape) unroundedTaps.resize(centre + 1);
                for (std::size_t k = 0; k <= budget; ++k)
                {
                    if ((k & 4095) == 0) cancellation(stop);
                    const auto value = target.magnitude(double(k) * rate / double(fftSize));
                    if (!(value > 0) || !std::isfinite(value))
                    { error = "Linear-phase parametric EQ analytic response is not finite."; return false; }
                    targetAtBins[k] = value;
                    spectrum[k] = value;
                    if (k && k < budget) spectrum[fftSize - k] = value;
                }
                transform(spectrum, true, stop);
                for (std::size_t distance = 0; distance <= centre; ++distance)
                {
                    const auto value = distance ? .5 * (spectrum[distance].real() + spectrum[fftSize - distance].real()) : spectrum[0].real();
                    const auto window = .5 * (1.0 + std::cos(std::numbers::pi * double(distance) / double(centre + 1)));
                    const double unrounded = value * window;
                    if (!storeSymmetric(distance, unrounded))
                    { error = "Linear-phase parametric EQ FIR is not representable."; return false; }
                    if (shape) unroundedTaps[distance] = unrounded;
                }
            }
            std::fill(spectrum.begin(), spectrum.end(), Complex{});
            for (std::size_t i = 0; i < count; ++i) spectrum[i] = double(candidate.impulse[i]);
            transform(spectrum, false, stop);
            bool phaseValid = true;
            const auto inspectMagnitude = [&](double hz, double magnitude, double wanted)
            {
                const double difference = magnitude > 0 && wanted > 0 ? std::abs(20.0 * std::log10(magnitude / wanted))
                    : std::numeric_limits<double>::infinity();
                if (!std::isfinite(difference) || difference > candidate.maximumErrorDb)
                { candidate.maximumErrorDb = difference; candidate.worstErrorHz = hz; }
            };
            // Include DC, Nyquist and the complete internal-rate spectrum;
            // ultrasonic bins are not silently assigned an endpoint plateau.
            for (std::size_t k = 0; k <= budget; ++k)
            {
                if ((k & 4095) == 0) cancellation(stop);
                const auto hz = double(k) * rate / double(fftSize);
                const auto magnitude = std::abs(spectrum[k]);
                inspectMagnitude(hz, magnitude, reuse ? shape->targetBins[k] * gainRatio : targetAtBins[k]);
                const auto aligned = spectrum[k] * std::polar(1., 2.0 * std::numbers::pi * hz / rate * double(centre));
                phaseValid &= aligned.real() > 0 && std::abs(aligned.imag()) <= std::max(1e-10, magnitude * 1e-6);
            }
            std::vector<double> probes{20.0, std::min(20000.0, rate * .5)};
            for (const auto& band : settings.bands)
            {
                const double centreHz = std::min(double(band.frequencyHz), .45 * rate);
                for (double width : {-.5, -.25, 0., .25, .5})
                    probes.push_back(std::clamp(centreHz * std::exp2(width / double(band.q)), 0.0, rate * .5));
            }
            for (const auto hz : probes)
            {
                const auto centred = centredResponse(candidate.impulse, centre, rate, hz, stop);
                inspectMagnitude(hz, std::abs(centred), target.magnitude(hz));
                // A negative centred response would add a phase inversion.
                phaseValid &= centred > 0;
            }
            if (phaseValid && std::isfinite(candidate.maximumErrorDb)
                && candidate.maximumErrorDb <= LinearParametricEq::maximumErrorDb)
            {
                if (shape && !reuse) *shape = {settings, std::move(unroundedTaps), std::move(targetAtBins)};
                result = std::move(candidate);
                return true;
            }
            if (reuse)
            {
                // Retain the existing admission decision at a numerical boundary.
                // Clearing the cache ensures the retry uses the full design once.
                *shape = {};
                return designFir(settings, rate, fixedTaps, result, error, stop, preferShorter, adjustableShelfQ, shape);
            }
            candidate.impulse.clear(); result = std::move(candidate);
            if (fixedTaps || budget == 131072)
            {
                error = "Linear-phase parametric EQ exceeds its sampled 0.10 dB/linear-phase FIR admission at "
                    + std::to_string(result.worstErrorHz) + " Hz (" + std::to_string(result.maximumErrorDb)
                    + " dB). Requested controls retained; audible filter unchanged.";
                return false;
            }
        }
    }
    catch (const Cancelled&) { result = {}; error = "Linear-phase parametric EQ design cancelled."; return false; }
    catch (...) { result = {}; error = "Linear-phase parametric EQ design allocation or transform failed."; return false; }
}
}

bool LinearParametricEq::design(const EqSettings& settings, double rate, std::size_t fixedTaps,
                               Design& result, std::string& error, const std::atomic<bool>* stop,
                               bool preferShorter, bool adjustableShelfQ)
{
    return designFir(settings, rate, fixedTaps, result, error, stop, preferShorter, adjustableShelfQ, nullptr);
}

struct LinearParametricEq::Impl
{
    struct Candidate
    {
        EqSettings settings;
        Design designed;
        MatrixConvolver::PreparedKernel kernel;
        ScheduledStereoFir::Bank bank;
        std::uint64_t generation = 0;
    };
    MatrixConvolver uniform;
    ScheduledStereoFir scheduled;
    bool useScheduled = false;
    bool adjustableShelfQ = false;
    std::unique_ptr<Candidate> active, inFlight;
    Candidate* rendering = nullptr; // Audio only while prepared.
    std::atomic<Candidate*> pendingCandidate{nullptr};
    std::atomic<std::uint64_t> accepted{0}, rejected{0};
    std::atomic<bool> stopping{false}, ready{false}, working{false}, cancelled{false};
    std::atomic<std::size_t> taps{0}, delay{0}, history{0};
    std::atomic<double> errorDb{0};
    std::atomic<std::atomic<std::uint64_t>*> changes{nullptr};
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    EqSettings audible, attempted;
    FirShape shape; // Owner during preparation, then only the design worker.
    std::vector<float> coefficients;
    std::string errorText;
    double rate = 0;
    const void* owner = nullptr;
    ReadSettings readSettings = nullptr;
    std::uint64_t generation = 0;
    void noteChange() noexcept
    { if (auto* counter = changes.load(std::memory_order_acquire)) counter->fetch_add(1, std::memory_order_acq_rel); }

    void acknowledge()
    {
        if (!inFlight) return;
        if (accepted.load(std::memory_order_acquire) == inFlight->generation)
        {
            std::lock_guard lock(mutex);
            audible = inFlight->settings; coefficients = std::move(inFlight->designed.impulse);
            errorDb.store(inFlight->designed.maximumErrorDb, std::memory_order_release);
            active = std::move(inFlight); // ACK includes old scheduled-job retirement.
        }
        else if (rejected.load(std::memory_order_acquire) == inFlight->generation)
        {
            std::lock_guard lock(mutex);
            errorText = "Linear-phase parametric EQ update was cancelled; requested controls are unapplied.";
            inFlight.reset();
        }
    }
    void run() noexcept
    {
        try
        {
            while (!stopping.load(std::memory_order_acquire))
            {
                acknowledge();
                EqSettings requested;
                if (!readSettings(owner, requested))
                { std::unique_lock lock(mutex); wake.wait_for(lock, std::chrono::milliseconds(20)); continue; }
                bool needsDesign = false;
                {
                    std::lock_guard lock(mutex);
                    if (!inFlight && requested != attempted && requested == audible)
                    { attempted = requested; errorText.clear(); } // Returning to the heard tuning needs no duplicate FIR.
                    needsDesign = !inFlight && requested != attempted;
                    if (needsDesign) { attempted = requested; errorText.clear(); }
                    working.store(bool(inFlight) || needsDesign, std::memory_order_release);
                }
                if (needsDesign)
                {
                    noteChange();
                    auto candidate = std::make_unique<Candidate>(); candidate->settings = requested;
                    std::string failure;
                    bool valid = designFir(requested, rate, taps.load(std::memory_order_relaxed), candidate->designed,
                                           failure, &stopping, false, adjustableShelfQ, &shape);
                    if (valid && !stopping.load(std::memory_order_acquire))
                    {
                        if (useScheduled) valid = ScheduledStereoFir::prepareBank(candidate->designed.impulse, candidate->bank);
                        else
                        {
                            MatrixConvolver::Matrix matrix;
                            matrix[0] = matrix[3] = candidate->designed.impulse;
                            matrix[1].assign(matrix[0].size(), 0); matrix[2].assign(matrix[0].size(), 0);
                            valid = MatrixConvolver::prepareKernel(matrix, candidate->kernel);
                        }
                        if (!valid) failure = "Linear-phase parametric EQ live convolution preparation failed.";
                    }
                    if (stopping.load(std::memory_order_acquire)) break;
                    // Complete this coherent request even if a drag has since
                    // advanced. Discarding every superseded design could starve
                    // audible updates until mouse release. After audio ACK the
                    // next poll coalesces directly to the newest control values.
                    if (valid)
                    {
                        candidate->generation = ++generation;
                        inFlight = std::move(candidate);
                        pendingCandidate.store(inFlight.get(), std::memory_order_release);
                    }
                    else { std::lock_guard lock(mutex); errorText = std::move(failure); }
                }
                {
                    std::unique_lock lock(mutex);
                    working.store(bool(inFlight), std::memory_order_release);
                    wake.wait_for(lock, std::chrono::milliseconds(20), [&] { return stopping.load(std::memory_order_acquire); });
                }
            }
        }
        catch (...)
        {
            std::lock_guard lock(mutex);
            errorText = "Linear-phase parametric EQ live worker failed; requested controls may be unapplied.";
        }
        working.store(false, std::memory_order_release);
    }
};
LinearParametricEq::LinearParametricEq() : impl(std::make_unique<Impl>()) {}
LinearParametricEq::~LinearParametricEq() { release(audibleSettings()); }
bool LinearParametricEq::prepare(const EqSettings& settings, double rate, const void* owner, ReadSettings readSettings,
                                 bool preferShorter, bool adjustableShelfQ)
{
    release(settings);
    auto& s = *impl;
    s.cancelled.store(false, std::memory_order_release);
    Design designed; std::string error;
    if (!owner || !readSettings || !designFir(settings, rate, 0, designed, error, nullptr, preferShorter, adjustableShelfQ, &s.shape))
    { std::lock_guard lock(s.mutex); s.errorText = std::move(error); return false; }
    try
    {
        s.useScheduled = designed.impulse.size() > ScheduledStereoFir::headSamples;
        s.adjustableShelfQ = adjustableShelfQ;
        bool prepared = false;
        if (s.useScheduled) prepared = s.scheduled.prepare(designed.impulse);
        else
        {
            MatrixConvolver::Matrix matrix;
            matrix[0] = matrix[3] = designed.impulse;
            matrix[1].assign(matrix[0].size(), 0); matrix[2].assign(matrix[0].size(), 0);
            prepared = s.uniform.prepareLive(matrix);
        }
        if (!prepared) { std::lock_guard lock(s.mutex); s.errorText = "Linear-phase parametric EQ convolution preparation failed."; return false; }
        s.rate = rate; s.owner = owner; s.readSettings = readSettings;
        s.taps.store(designed.impulse.size(), std::memory_order_relaxed);
        s.delay.store(MatrixConvolver::latencySamples + designed.groupDelaySamples, std::memory_order_relaxed);
        s.history.store(s.useScheduled ? s.scheduled.preparedInputHistorySamples() : s.uniform.preparedInputHistorySamples(), std::memory_order_relaxed);
        s.errorDb.store(designed.maximumErrorDb, std::memory_order_relaxed);
        {
            std::lock_guard lock(s.mutex);
            s.audible = s.attempted = settings; s.coefficients = std::move(designed.impulse); s.errorText.clear();
        }
        s.accepted.store(0); s.rejected.store(0); s.generation = 0;
        s.stopping.store(false, std::memory_order_release);
        s.worker = std::thread([&s] { s.run(); });
        s.ready.store(true, std::memory_order_release);
        return true;
    }
    catch (...)
    {
        release(settings);
        std::lock_guard lock(s.mutex); s.errorText = "Linear-phase parametric EQ preparation allocation failed.";
        return false;
    }
}
void LinearParametricEq::release(const EqSettings& requested)
{
    auto& s = *impl;
    const bool wasReady = s.ready.exchange(false, std::memory_order_acq_rel);
    s.stopping.store(true, std::memory_order_release); s.wake.notify_one();
    if (s.worker.joinable()) s.worker.join();
    s.acknowledge(); // Quiescent: retain an audio ACK not yet polled by worker.
    if (wasReady)
    {
        std::lock_guard lock(s.mutex);
        s.cancelled.store(bool(s.inFlight) || requested != s.audible, std::memory_order_release);
    }
    s.uniform.release(); s.scheduled.release(); // Retire references before banks.
    s.shape = {};
    s.pendingCandidate.store(nullptr); s.rendering = nullptr; s.active.reset(); s.inFlight.reset();
    s.working.store(false); s.taps.store(0); s.delay.store(0); s.history.store(0);
    s.owner = nullptr; s.readSettings = nullptr;
}
void LinearParametricEq::reset() noexcept
{
    auto& s = *impl;
    if (!s.ready.load(std::memory_order_acquire)) return;
    if (s.useScheduled) s.scheduled.reset(); else s.uniform.reset();
    if (auto* candidate = s.pendingCandidate.exchange(nullptr, std::memory_order_acq_rel))
        s.rejected.store(candidate->generation, std::memory_order_release);
    if (s.rendering)
    { s.rejected.store(s.rendering->generation, std::memory_order_release); s.rendering = nullptr; }
}
void LinearParametricEq::process(float* left, float* right, std::size_t frames) noexcept
{
    auto& s = *impl;
    if (!s.ready.load(std::memory_order_acquire)) { std::fill_n(left, frames, 0); std::fill_n(right, frames, 0); return; }
    if (s.working.load(std::memory_order_acquire)) s.noteChange();
    if (!s.rendering)
        if (auto* candidate = s.pendingCandidate.exchange(nullptr, std::memory_order_acq_rel))
        {
            const auto fade = std::size_t(std::ceil(s.rate * .020));
            if (s.useScheduled ? s.scheduled.beginTransition(candidate->bank, fade) : s.uniform.beginTransition(candidate->kernel, fade))
                s.rendering = candidate;
            else s.rejected.store(candidate->generation, std::memory_order_release);
        }
    if (s.useScheduled) s.scheduled.process(left, right, left, right, frames);
    else s.uniform.process(left, right, left, right, frames);
    if (s.rendering && (s.useScheduled
        ? !s.scheduled.transitionPending() && s.scheduled.activeBank() == &s.rendering->bank
        : !s.uniform.transitionPending() && s.uniform.activeKernel() == &s.rendering->kernel))
    {
        const auto generation = s.rendering->generation; s.rendering = nullptr;
        s.accepted.store(generation, std::memory_order_release);
        s.noteChange();
    }
}
void LinearParametricEq::observeChanges(std::atomic<std::uint64_t>* counter) noexcept
{ impl->changes.store(counter, std::memory_order_release); }
bool LinearParametricEq::pending(const EqSettings& requested) const noexcept
{
    const auto& s = *impl; std::lock_guard lock(s.mutex);
    return s.ready.load(std::memory_order_acquire) && (s.working.load(std::memory_order_acquire) || requested != s.attempted);
}
bool LinearParametricEq::requestedIsAudible(const EqSettings& requested) const noexcept
{
    const auto& s = *impl; std::lock_guard lock(s.mutex);
    return s.ready.load(std::memory_order_acquire) && !s.working.load(std::memory_order_acquire) && requested == s.audible;
}
EqSettings LinearParametricEq::audibleSettings() const { std::lock_guard lock(impl->mutex); return impl->audible; }
std::string LinearParametricEq::error() const { std::lock_guard lock(impl->mutex); return impl->errorText; }
bool LinearParametricEq::cancelledOnRelease() const noexcept { return impl->cancelled.load(std::memory_order_acquire); }
std::size_t LinearParametricEq::tapCount() const noexcept { return impl->taps.load(std::memory_order_acquire); }
std::size_t LinearParametricEq::groupDelaySamples() const noexcept { const auto n = tapCount(); return n ? (n - 1) / 2 : 0; }
std::size_t LinearParametricEq::latencySamples() const noexcept { return impl->delay.load(std::memory_order_acquire); }
std::size_t LinearParametricEq::inputHistorySamples() const noexcept { return impl->history.load(std::memory_order_acquire); }
double LinearParametricEq::measuredErrorDb() const noexcept { return impl->errorDb.load(std::memory_order_acquire); }
std::vector<float> LinearParametricEq::impulse() const { std::lock_guard lock(impl->mutex); return impl->coefficients; }
}
