#include "CompressorKernel.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>

namespace aura
{
namespace
{
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
constexpr std::uint32_t magic = 0x31504d43u; // CMP1.
constexpr std::uint32_t extendedMagic = 0x32504d43u; // CMP2.
float snap(float value, double scale) noexcept
{
    return float(std::round(double(value) * scale) / scale);
}
std::uint32_t readLE(const std::uint8_t *bytes) noexcept
{
    std::uint32_t value = 0;
    for (int n = 0; n < 4; ++n) value |= std::uint32_t(bytes[n]) << (8 * n);
    return value;
}
void writeLE(std::uint8_t *bytes, std::uint32_t value) noexcept
{
    for (int n = 0; n < 4; ++n) bytes[n] = std::uint8_t(value >> (8 * n));
}
bool finiteFloat(float value) noexcept
{
    return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
}
void clear(float *left, float *right, std::size_t frames) noexcept
{
    if (left) std::fill_n(left, frames, 0.f);
    if (right) std::fill_n(right, frames, 0.f);
}
double timePole(float milliseconds, double sampleRate) noexcept
{
    return std::exp(-1. / (double(milliseconds) * .001 * sampleRate));
}
double highpassPole(float hz, double sampleRate) noexcept
{
    // Bilinear transform of s/(s + wc), prewarped to the requested Fc.
    // The complete range 1..300 Hz is below Nyquist even at 8 kHz. Each
    // interpolated pole stays in (0,1), with b0 = -b1 = (1 + pole) / 2.
    // OFF keeps a useful hot filter, excluded from the detector; 1 Hz is the
    // cold OFF starting point, not an extra programme high-pass.
    const double g = std::tan(std::numbers::pi * std::max(1.0, double(hz)) / sampleRate);
    return (1. - g) / (1. + g);
}
// Quadratic soft knee, expressed as positive attenuation. The equivalent
// input/output law is described by Giannoulis, Massberg and Reiss (JAES 2012),
// equations 4-7. This implementation uses an instantaneous stereo detector
// and independently smooths the requested reduction in the dB domain.
// https://joshreiss.github.io/documents/2012/GiannoulisMassbergReiss-dynamicrangecompression-JAES2012.pdf
double staticReduction(double inputDb, const CompressorSettings &settings) noexcept
{
    if (settings.ratio == 1) return 0;
    const double over = inputDb - double(settings.thresholdDb);
    const double slope = 1. - 1. / double(settings.ratio);
    const double knee = settings.kneeDb;
    if (knee == 0) return over > 0 ? slope * over : 0.;
    if (over <= -.5 * knee) return 0;
    if (over >= .5 * knee) return slope * over;
    const double within = over + .5 * knee;
    return slope * within * within / (2. * knee);
}
double quietDetectorCeiling(const CompressorSettings &settings) noexcept
{
    if (settings.ratio == 1) return std::numeric_limits<double>::infinity();
    // Stop short of the knee so rounding of pow/log10 cannot move the
    // boundary. At or near the knee we still evaluate the original curve.
    const double quietDb = double(settings.thresholdDb) - .5 * settings.kneeDb - .01;
    return std::pow(10., quietDb / 20.);
}
} // namespace

bool CompressorKernel::validRate(double sampleRate) noexcept
{
    return std::isfinite(sampleRate) && sampleRate >= minimumSampleRate && sampleRate <= maximumSampleRate;
}
bool CompressorKernel::validSettings(const Settings &s) noexcept
{
    return std::isfinite(s.thresholdDb) && s.thresholdDb >= -72 && s.thresholdDb <= 0
        && std::isfinite(s.ratio) && s.ratio >= 1 && s.ratio <= 20
        && std::isfinite(s.attackMs) && s.attackMs >= .1f && s.attackMs <= 200
        && std::isfinite(s.releaseMs) && s.releaseMs >= 10 && s.releaseMs <= 2000
        && std::isfinite(s.kneeDb) && s.kneeDb >= 0 && s.kneeDb <= 24
        && std::isfinite(s.makeupDb) && s.makeupDb >= 0 && s.makeupDb <= 12
        && std::isfinite(s.mix) && s.mix >= 0 && s.mix <= 1
        && std::isfinite(s.detectorHighpassHz) && s.detectorHighpassHz >= 0 && s.detectorHighpassHz <= 300;
}
CompressorKernel::Settings CompressorKernel::canonical(const Settings &s) noexcept
{
    return {snap(s.thresholdDb, 100), snap(s.ratio, 100), snap(s.attackMs, 100),
            snap(s.releaseMs, 10), snap(s.kneeDb, 100), snap(s.makeupDb, 100), snap(s.mix, 1000),
            snap(s.detectorHighpassHz, 1)};
}
double CompressorKernel::gainReductionDb(double inputDb, const Settings &s) noexcept
{
    if (!validSettings(s) || std::isnan(inputDb) || inputDb == std::numeric_limits<double>::infinity())
        return std::numeric_limits<double>::quiet_NaN();
    if (inputDb == -std::numeric_limits<double>::infinity()) return 0;
    return staticReduction(inputDb, canonical(s));
}
bool CompressorKernel::encodeState(const Settings &settings,
                                 std::array<std::uint8_t, stateSize> &bytes) noexcept
{
    if (!validSettings(settings) || settings.detectorHighpassHz != 0) return false;
    const auto s = canonical(settings);
    const std::array<float, 7> fields{s.thresholdDb, s.ratio, s.attackMs, s.releaseMs,
                                     s.kneeDb, s.makeupDb, s.mix};
    writeLE(bytes.data(), magic);
    for (std::size_t n = 0; n < fields.size(); ++n)
        writeLE(bytes.data() + 4 + 4 * n, std::bit_cast<std::uint32_t>(fields[n]));
    return true;
}
bool CompressorKernel::encodeState(const Settings &settings,
                                 std::array<std::uint8_t, extendedStateSize> &bytes) noexcept
{
    if (!validSettings(settings)) return false;
    const auto s = canonical(settings);
    const std::array<float, 8> fields{s.thresholdDb, s.ratio, s.attackMs, s.releaseMs,
                                     s.kneeDb, s.makeupDb, s.mix, s.detectorHighpassHz};
    writeLE(bytes.data(), extendedMagic);
    for (std::size_t n = 0; n < fields.size(); ++n)
        writeLE(bytes.data() + 4 + 4 * n, std::bit_cast<std::uint32_t>(fields[n]));
    return true;
}
bool CompressorKernel::decodeState(const void *data, std::size_t size, Settings &output) noexcept
{
    if (!data || (size != stateSize && size != extendedStateSize)) return false;
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    const bool extended = size == extendedStateSize;
    if (readLE(bytes) != (extended ? extendedMagic : magic)) return false;
    std::array<float, 8> fields{};
    for (std::size_t n = 0; n < (extended ? 8u : 7u); ++n)
        fields[n] = std::bit_cast<float>(readLE(bytes + 4 + 4 * n));
    const Settings candidate{fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6], fields[7]};
    if (!validSettings(candidate)) return false;
    output = canonical(candidate);
    return true;
}
void CompressorKernel::Ramp::reset(double value) noexcept
{
    current = target = value;
    step = 0;
    remaining = 0;
}
void CompressorKernel::Ramp::setTarget(double value, int frames) noexcept
{
    if (target == value) return;
    target = value;
    remaining = frames;
    step = (target - current) / double(frames);
}
double CompressorKernel::Ramp::next() noexcept
{
    if (remaining > 0)
    {
        current += step;
        if (--remaining == 0) current = target;
    }
    return current;
}
double CompressorKernel::DetectorHighpass::next(double input, double pole) noexcept
{
    const double output = .5 * (1. + pole) * (input - previousInput) + pole * previousOutput;
    previousInput = input;
    previousOutput = output;
    return output;
}
bool CompressorKernel::prepare(const Settings &settings, double sampleRate) noexcept
{
    release();
    if (!validRate(sampleRate) || !validSettings(settings)) return false;
    rate = sampleRate;
    requested = canonical(settings);
    quietCeiling = quietDetectorCeiling(requested);
    rampLength = std::max(1, int(std::round(rate * .02)));
    attackPole = timePole(requested.attackMs, rate);
    releasePole = timePole(requested.releaseMs, rate);
    prepared = true;
    reset();
    return true;
}
bool CompressorKernel::setSettings(const Settings &settings) noexcept
{
    if (!prepared || !validSettings(settings)) return false;
    const auto candidate = canonical(settings);
    if (candidate == requested) return true;
    requested = candidate;
    quietCeiling = quietDetectorCeiling(requested);
    attackPole = timePole(requested.attackMs, rate);
    releasePole = timePole(requested.releaseMs, rate);
    makeup.setTarget(std::pow(10., double(requested.makeupDb) / 20.), rampLength);
    wet.setTarget(requested.mix, rampLength);
    if (requested.detectorHighpassHz > 0)
        detectorPole.setTarget(highpassPole(requested.detectorHighpassHz, rate), rampLength);
    detectorMix.setTarget(requested.detectorHighpassHz > 0 ? 1. : 0., rampLength);
    // Filter histories and the reduction envelope survive all live changes.
    return true;
}
bool CompressorKernel::process(float *left, float *right, std::size_t frames) noexcept
{
    blockReduction = 0;
    if (!prepared || !left || !right)
    {
        clear(left, right, frames);
        return false;
    }
    // Inspect the complete input before touching samples or runtime histories.
    for (std::size_t n = 0; n < frames; ++n)
        if (!finiteFloat(left[n]) || !finiteFloat(right[n]))
        {
            clear(left, right, frames);
            return false;
        }
    // Commit histories only after the whole block succeeds. An overflow can
    // occur with valid makeup and huge finite input; it is a failed block,
    // never an excuse to clip to the float range or leave earlier audio behind.
    auto nextMakeup = makeup, nextWet = wet;
    auto nextDetectorPole = detectorPole, nextDetectorMix = detectorMix;
    auto nextDetectorFilters = detectorFilters;
    double nextReduction = reduction, maximumReduction = 0;
    for (std::size_t n = 0; n < frames; ++n)
    {
        const double dryLeft = left[n], dryRight = right[n];
        double peak = std::max(std::abs(dryLeft), std::abs(dryRight));
        const double filterPole = nextDetectorPole.next();
        const double filteredLeft = nextDetectorFilters[0].next(dryLeft, filterPole);
        const double filteredRight = nextDetectorFilters[1].next(dryRight, filterPole);
        if (!std::isfinite(filteredLeft) || !std::isfinite(filteredRight))
        {
            clear(left, right, frames);
            return false;
        }
        const double detectorWeight = nextDetectorMix.next();
        if (detectorWeight != 0.)
        {
            const double filteredPeak = std::max(std::abs(filteredLeft), std::abs(filteredRight));
            // Blend magnitudes, not signed waveforms: an enabling transition
            // must not cancel its detector simply because HPF phase differs.
            peak = detectorWeight == 1. ? filteredPeak
                : (1. - detectorWeight) * peak + detectorWeight * filteredPeak;
        }
        const double targetReduction = peak > quietCeiling
            ? staticReduction(20. * std::log10(peak), requested) : 0.;
        const double pole = targetReduction > nextReduction ? attackPole : releasePole;
        nextReduction += (targetReduction - nextReduction) * (1. - pole);
        maximumReduction = std::max(maximumReduction, nextReduction);
        const double mix = nextWet.next();
        const double makeupGain = nextMakeup.next();
        if (mix == 0.) continue; // The unchanged input was already validated.
        const double wetGain = nextReduction == 0. ? makeupGain : makeupGain * std::pow(10., -nextReduction / 20.);
        const double gain = (1. - mix) + mix * wetGain;
        const double outputLeft = dryLeft * gain, outputRight = dryRight * gain;
        if (!std::isfinite(outputLeft) || !std::isfinite(outputRight)
            || std::abs(outputLeft) > double(std::numeric_limits<float>::max())
            || std::abs(outputRight) > double(std::numeric_limits<float>::max()))
        {
            clear(left, right, frames);
            return false;
        }
        // Exact unity keeps original float bits, including signed zero and
        // subnormals. Detector/envelope histories still advance while dry.
        if (gain != 1.)
        {
            left[n] = float(outputLeft);
            right[n] = float(outputRight);
        }
    }
    makeup = nextMakeup;
    wet = nextWet;
    detectorPole = nextDetectorPole;
    detectorMix = nextDetectorMix;
    detectorFilters = nextDetectorFilters;
    reduction = nextReduction;
    blockReduction = maximumReduction;
    return true;
}
void CompressorKernel::reset() noexcept
{
    reduction = blockReduction = 0;
    makeup.reset(prepared ? std::pow(10., double(requested.makeupDb) / 20.) : 1.);
    wet.reset(prepared ? double(requested.mix) : 1.);
    detectorFilters = {};
    detectorPole.reset(prepared ? highpassPole(requested.detectorHighpassHz, rate) : 0.);
    detectorMix.reset(prepared && requested.detectorHighpassHz > 0 ? 1. : 0.);
}
void CompressorKernel::release() noexcept
{
    prepared = false;
    rate = attackPole = releasePole = 0;
    requested = {};
    rampLength = 1;
    reset();
}
} // namespace aura
