#include "GraphicEqDesign.h"
#include "SampleRates.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>
#include <iomanip>
#include <sstream>
#include <utility>

namespace aura
{
namespace
{
using Complex = std::complex<double>;
struct DesignCancelled {};

// A Tukey window with an untapered central 75% of the impulse. Keep a
// cosine roll-off at the ends while reducing smoothing at sharp EQ corners.
double shortLinearWindow(std::size_t distance, std::size_t halfLength) noexcept
{
    const double rolloff = 4.0 * double(distance) / double(halfLength) - 3.0;
    return rolloff <= 0.0 ? 1.0 : .5 * (1.0 + std::cos(std::numbers::pi * rolloff));
}

void checkCancelled(const std::atomic<bool>* cancel)
{ if (cancel && cancel->load(std::memory_order_relaxed)) throw DesignCancelled{}; }
bool valid(const GraphicEqCurve& curve) noexcept
{
    if (curve.points.empty() || curve.points.size() > GraphicEqDesign::maxPoints
        || !std::isfinite(curve.preampDb) || curve.preampDb < -24 || curve.preampDb > 0) return false;
    double previous = 0;
    for (const auto& point : curve.points)
    {
        if (!std::isfinite(point.frequencyHz) || point.frequencyHz < 20 || point.frequencyHz > 20000
            || point.frequencyHz <= previous || !std::isfinite(point.gainDb)
            || point.gainDb < -100 || point.gainDb > 24) return false;
        previous = point.frequencyHz;
    }
    return true;
}
double gainAt(const GraphicEqCurve& curve, double hz) noexcept
{
    if (hz <= curve.points.front().frequencyHz) return curve.points.front().gainDb;
    if (hz >= curve.points.back().frequencyHz) return curve.points.back().gainDb;
    const auto right = std::lower_bound(curve.points.begin(), curve.points.end(), hz,
        [](const GraphicEqPoint& point, double frequency) { return point.frequencyHz < frequency; });
    const auto& left = *(right - 1);
    const double fraction = std::log1p((hz - left.frequencyHz) / left.frequencyHz)
        / std::log1p((right->frequencyHz - left.frequencyHz) / left.frequencyHz);
    return left.gainDb + fraction * (right->gainDb - left.gainDb);
}
// A private bounded radix-2 transform for stopped design work. The runtime
// convolver keeps its own established 512-point transform and callback contract.
void transform(std::vector<Complex>& values, bool inverse, const std::atomic<bool>* cancel)
{
    checkCancelled(cancel);
    const auto size = values.size();
    for (std::size_t i = 1, reversed = 0; i < size; ++i)
    {
        auto bit = size >> 1;
        for (; reversed & bit; bit >>= 1) reversed ^= bit;
        reversed ^= bit;
        if (i < reversed) std::swap(values[i], values[reversed]);
    }
    for (std::size_t width = 2; width <= size; width <<= 1)
    {
        checkCancelled(cancel);
        const double angle = (inverse ? 2.0 : -2.0) * std::numbers::pi / double(width);
        const Complex step{std::cos(angle), std::sin(angle)};
        for (std::size_t block = 0; block < size; block += width)
        {
            Complex rotation{1, 0};
            for (std::size_t i = 0; i < width / 2; ++i)
            {
                const auto even = values[block + i];
                const auto odd = values[block + i + width / 2] * rotation;
                values[block + i] = even + odd;
                values[block + i + width / 2] = even - odd;
                rotation *= step;
            }
        }
    }
    if (inverse) for (auto& value : values) value /= double(size);
}
double responseDb(const std::vector<float>& impulse, double rate, double hz) noexcept
{
    const double angle = -2.0 * std::numbers::pi * hz / rate;
    const Complex step{std::cos(angle), std::sin(angle)};
    Complex rotation{1, 0}, total{};
    for (const float tap : impulse) { total += double(tap) * rotation; rotation *= step; }
    const double magnitude = std::abs(total);
    return magnitude > 0 ? 20.0 * std::log10(magnitude) : -std::numeric_limits<double>::infinity();
}

double signedLinearResponseDb(const std::vector<float>& impulse, double rate, double hz) noexcept
{
    const double angle = 2.0 * std::numbers::pi * hz / rate;
    const Complex step{std::cos(angle), std::sin(angle)};
    const auto centre = (impulse.size() - 1) / 2;
    Complex rotation = step;
    double amplitude = impulse[centre];
    for (std::size_t tap = centre + 1; tap < impulse.size(); ++tap)
    {
        amplitude += 2.0 * double(impulse[tap]) * rotation.real();
        rotation *= step;
    }
    return amplitude > 0 ? 20.0 * std::log10(amplitude) : -std::numeric_limits<double>::infinity();
}
}
bool GraphicEqDesign::validate(const GraphicEqCurve& curve, std::string& error)
{
    error.clear();
    if (valid(curve)) return true;
    error = "GraphicEQ requires 1..1024 increasing finite 20..20000 Hz points, gains -100..24 dB and preamp -24..0 dB.";
    return false;
}
double GraphicEqDesign::targetDb(const GraphicEqCurve& curve, double frequencyHz) noexcept
{
    return valid(curve) && std::isfinite(frequencyHz) && frequencyHz >= 0
        ? gainAt(curve, frequencyHz) + curve.preampDb : std::numeric_limits<double>::quiet_NaN();
}
std::size_t GraphicEqDesign::tapCount(std::uint32_t rate, PhaseMode phase) noexcept
{
    if (!supportedInternalProcessingSampleRate(rate) || !validPhase(phase)) return 0;
    const std::size_t base = phase == PhaseMode::shortLinearPhase ? 4096 : 16384;
    return base * (rate > 192000 ? 8 : rate > 96000 ? 4 : rate > 48000 ? 2 : 1);
}
bool GraphicEqDesign::design(const GraphicEqCurve& curve, std::uint32_t rate, Result& result, std::string& error,
                             PhaseMode phaseMode, const std::atomic<bool>* cancel)
{ return designInternal(curve, rate, result, error, phaseMode, 0, cancel); }
bool GraphicEqDesign::designFixed(const GraphicEqCurve& curve, std::uint32_t rate, std::size_t preparedTaps,
                                  Result& result, std::string& error, PhaseMode phaseMode, const std::atomic<bool>* cancel)
{
    if (!preparedTaps) { result = {}; error = "GraphicEQ fixed tap count is invalid."; return false; }
    return designInternal(curve, rate, result, error, phaseMode, preparedTaps, cancel);
}
bool GraphicEqDesign::designInternal(const GraphicEqCurve& curve, std::uint32_t rate, Result& result, std::string& error,
                                    PhaseMode phaseMode, std::size_t fixedTaps, const std::atomic<bool>* cancel)
{
    result = {};
    error.clear();
    if (!validPhase(phaseMode))
    { error = "GraphicEQ phase mode is unsupported."; return false; }
    if (!validate(curve, error)) return false;
    const bool linear = isLinearPhase(phaseMode);
    const auto rateLength = tapCount(rate, phaseMode);
    if (!rateLength) { error = "GraphicEQ internal sample rate is unsupported."; return false; }
    if (fixedTaps > maxTaps) { error = "GraphicEQ fixed tap count is invalid."; return false; }
    const auto fixedLength = fixedTaps ? fixedTaps + (linear ? 1 : 0) : 0;
    if (fixedTaps && (fixedLength < rateLength || fixedLength > maxTaps || (fixedLength & (fixedLength - 1))))
    { error = "GraphicEQ fixed tap count does not match its phase and sample-rate budget."; return false; }
    const auto initialLength = fixedTaps ? fixedLength : rateLength;
    const auto finalLength = fixedTaps ? fixedLength : maxTaps;
    try
    {
      for (std::size_t length = initialLength, attempt = 1;; length *= 2, ++attempt)
      {
        checkCancelled(cancel);
        const auto size = length * 2;
        std::vector<Complex> spectrum(size);
        if (!linear)
        {
            constexpr double dbToLog = std::numbers::ln10 / 20.0;
            for (std::size_t k = 0; k <= length; ++k)
            {
                const double logMagnitude = gainAt(curve, double(k) * double(rate) / double(size)) * dbToLog;
                spectrum[k] = Complex{logMagnitude, 0};
                if (k && k < length) spectrum[size - k] = spectrum[k];
            }
            transform(spectrum, true, cancel);
            spectrum[0] = Complex{spectrum[0].real(), 0};
            for (std::size_t k = 1; k < length; ++k) spectrum[k] = Complex{2.0 * spectrum[k].real(), 0};
            spectrum[length] = Complex{spectrum[length].real(), 0};
            std::fill(spectrum.begin() + length + 1, spectrum.end(), Complex{});
            transform(spectrum, false, cancel);
            for (auto& value : spectrum) value = std::exp(value);
        }
        else
        {
            for (std::size_t k = 0; k <= length; ++k)
            {
                spectrum[k] = Complex{std::pow(10.0, gainAt(curve, double(k) * double(rate) / double(size)) / 20.0), 0};
                if (k && k < length) spectrum[size - k] = spectrum[k];
            }
        }
        transform(spectrum, true, cancel);

        const bool tryShortWindow = phaseMode == PhaseMode::shortLinearPhase;
        std::vector<Complex> verification;
        for (const bool shortWindow : {false, true})
        {
            if (shortWindow && !tryShortWindow) break;
            Result candidate;
            candidate.sampleRate = rate;
            candidate.phaseMode = phaseMode;
            candidate.tapCount = linear ? length - 1 : length;
            candidate.groupDelaySamples = linear ? (candidate.tapCount - 1) / 2 : 0;
            candidate.attempts = attempt;
            candidate.impulse.resize(candidate.tapCount);
            const double preamp = std::pow(10.0, curve.preampDb / 20.0);
            for (std::size_t n = 0; n < candidate.tapCount; ++n)
            {
                double coefficient;
                if (!linear)
                {
                    const double window = .5 * (1.0 + std::cos(std::numbers::pi * double(n) / double(length)));
                    coefficient = spectrum[n].real() * window * preamp;
                }
                else
                {
                    const auto centre = candidate.groupDelaySamples;
                    const auto distance = n > centre ? n - centre : centre - n;
                    // Average the +/- inverse-FFT samples, then store the same
                    // float at both mirrored positions: symmetry survives rounding.
                    const double value = distance ? .5 * (spectrum[distance].real() + spectrum[size - distance].real())
                                                  : spectrum[0].real();
                    const double window = shortWindow ? shortLinearWindow(distance, centre + 1)
                        : .5 * (1.0 + std::cos(std::numbers::pi * double(distance) / double(centre + 1)));
                    coefficient = value * window * preamp;
                }
                if (!std::isfinite(coefficient) || std::abs(coefficient) > std::numeric_limits<float>::max())
                { error = "GraphicEQ FIR coefficient is not representable."; return false; }
                candidate.impulse[n] = float(coefficient);
            }
            // Measure the actual stored float kernel, after truncation/windowing.
            // Sharp curves may have a material error: expose it, never normalize or
            // adjust the source points to make that diagnostic pass.
            // Short mode keeps the inverse-transform samples until both window
            // choices are tried, so the first accepted Hann FIR still replays.
            auto& response = tryShortWindow ? verification : spectrum;
            const auto verificationSize = shortWindow ? length * 8 : size;
            response.assign(verificationSize, Complex{});
            for (std::size_t n = 0; n < candidate.tapCount; ++n)
            {
                // Centre the alternate FIR at time zero. Its signed real response
                // must stay positive, including beyond the audible-band grid.
                const auto index = shortWindow ? (verificationSize + n - candidate.groupDelaySamples) % verificationSize : n;
                response[index] = Complex{candidate.impulse[n], 0};
            }
            transform(response, false, cancel);
            candidate.maximumGridGainDb = -std::numeric_limits<double>::infinity();
            for (std::size_t k = 0; k <= verificationSize / 2; ++k)
            {
                const double hz = double(k) * double(rate) / double(verificationSize);
                if (!shortWindow && (hz < 20 || hz > 20000)) continue;
                const double magnitude = shortWindow ? response[k].real() : std::abs(response[k]);
                if (!(magnitude > 0) || !std::isfinite(magnitude))
                {
                    if (!shortWindow) { error = "GraphicEQ FIR response is not finite."; return false; }
                    candidate.maximumGridErrorDb = std::numeric_limits<double>::infinity();
                    candidate.worstGridErrorHz = hz;
                    break;
                }
                const double db = 20.0 * std::log10(magnitude);
                const double difference = std::abs(db - gainAt(curve, hz) - curve.preampDb);
                if (difference > candidate.maximumGridErrorDb)
                { candidate.maximumGridErrorDb = difference; candidate.worstGridErrorHz = hz; }
                candidate.maximumGridGainDb = std::max(candidate.maximumGridGainDb, db);
            }
            const auto inspect = [&](double hz, double target)
            {
                checkCancelled(cancel);
                const double db = shortWindow ? signedLinearResponseDb(candidate.impulse, rate, hz)
                    : responseDb(candidate.impulse, rate, hz);
                const double difference = std::abs(db - target);
                if (!shortWindow && !std::isfinite(difference)) return false;
                if (difference > candidate.maximumCriticalErrorDb)
                { candidate.maximumCriticalErrorDb = difference; candidate.worstCriticalErrorHz = hz; }
                return true;
            };
            for (std::size_t i = 0; i < curve.points.size(); ++i)
            {
                const auto& point = curve.points[i];
                if (!inspect(point.frequencyHz, point.gainDb + curve.preampDb)
                    || (i + 1 < curve.points.size() && !inspect(std::sqrt(point.frequencyHz * curve.points[i + 1].frequencyHz),
                        .5 * (point.gainDb + curve.points[i + 1].gainDb) + curve.preampDb)))
                { error = "GraphicEQ critical FIR response is not finite."; return false; }
            }
            candidate.maximumErrorDb = candidate.maximumGridErrorDb;
            candidate.worstErrorHz = candidate.worstGridErrorHz;
            if (candidate.maximumCriticalErrorDb > candidate.maximumErrorDb)
            { candidate.maximumErrorDb = candidate.maximumCriticalErrorDb; candidate.worstErrorHz = candidate.worstCriticalErrorHz; }
            candidate.qualityAccepted = candidate.maximumErrorDb <= GraphicEqDesign::maximumErrorDb;
            if (candidate.qualityAccepted)
            {
                result = std::move(candidate);
                return true;
            }
            // Keep the ordinary diagnostic if the alternate, stricter candidate
            // fares worse. No failed candidate supplies coefficients to playback.
            if (!shortWindow || candidate.maximumErrorDb < result.maximumErrorDb)
            {
                candidate.impulse.clear();
                result = std::move(candidate);
            }
        }
        if (length >= finalLength) break;
      }
      std::ostringstream detail;
      detail << std::setprecision(10) << "GraphicEQ FIR exceeds 0.10 dB fidelity limit: " << result.maximumErrorDb
          << " dB at " << result.worstErrorHz << " Hz, " << result.tapCount << " taps at " << rate
          << (fixedTaps ? " Hz. Live edit refused at the fixed prepared length; audible curve retained."
                        : " Hz. Curve and source retained; playback preparation refused.");
      error = detail.str(); return false;
    }
    catch (const DesignCancelled&) { result = {}; error = "GraphicEQ design cancelled."; return false; }
    catch (...) { error = "GraphicEQ design allocation or transform failed."; return false; }
}
}
