#include "SpectralProcessor.h"
#include "../../third_party/r8brain/fft/fft4g.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace aura
{
static_assert(std::atomic<float>::is_always_lock_free,
              "Spectral processing requires lock-free float atomics");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "Display telemetry requires lock-free counters");
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "Spectral state requires IEEE754 binary32 floats");
namespace
{
float neighborhoodBaseline(const std::vector<float>& bins, int k, int binCount, float floor) noexcept
{
    // Exclude the Hann main lobe (centre +/-2). Sum in ascending bin
    // order so the linked and independent paths retain their arithmetic.
    const int first = std::max(0, k - 16);
    const int end = std::min(binCount, k + 17);
    double sum = 0;
    for (int bin = first; bin < k - 2; ++bin)
        sum += bins[size_t(bin)];
    for (int bin = k + 3; bin < end; ++bin)
        sum += bins[size_t(bin)];
    return std::max(floor, float(sum / (end - first - 5)));
}

constexpr std::array<const char *, 15> ids{"depth",   "maxCut", "selectivity", "attack",
                                           "release", "lowHz",  "highHz",      "mix", "frequencyBias",
                                           "focusHz", "focusWidthOct", "focusGainDb", "protectLowHz", "protectHighHz", "stereoLink"};
constexpr std::array<float, 15> lower{0, 0, 3, 1, 20, 20, 1000, 0, -6, 20, .25f, -12, 20, 20, 0};
constexpr std::array<float, 15> upper{1, 12, 24, 200, 1000, 5000, 20000, 1, 6, 20000, 4, 12, 20000, 20000, 100};
constexpr std::array<float, 15> initial{.35f, 3, 9, 15, 180, 200, 12000, 1, 0, 1000, 1, 0, 2000, 6000, 100};
constexpr std::array<const char *, 15> names{"Depth",
                                            "Maximum cut (dB)",
                                            "Selectivity (dB above neighborhood)",
                                            "Attack (ms)",
                                            "Release (ms)",
                                            "Low frequency (Hz)",
                                            "High frequency (Hz)",
                                             "Mix", "Frequency bias (dB/oct)",
                                             "Focus frequency (Hz)", "Focus width (oct)",
                                             "Focus sensitivity (dB)", "Protected low frequency (Hz)",
                                             "Protected high frequency (Hz)", "Stereo link (%)"};
constexpr uint32_t legacyStateMagic = 0x53525031u; // SRP1: original 9 values.
constexpr uint32_t biasedStateMagic = 0x53525032u; // SRP2: original 9 values, then bias.
constexpr uint32_t focusedStateMagic = 0x53525033u; // SRP3: SRP2 values, then focus center/width/gain.
constexpr uint32_t shortStateMagic = 0x53525034u; // SRP4: fixed short-window mode, all 13 values.
constexpr uint32_t bassStateMagic = 0x53525035u; // SRP5: fixed bass-long mode, all 13 values.
constexpr uint32_t protectedStateMagic = 0x53525036u; // SRP6: Standard, 13 old values then protection.
constexpr uint32_t protectedShortStateMagic = 0x53525037u; // SRP7: Short, same 16-value layout.
constexpr uint32_t protectedBassStateMagic = 0x53525038u; // SRP8: Bass, same 16-value layout.
constexpr uint32_t linkedStateMagic = 0x53525039u; // SRP9: Standard, 16 old values then stereo link.
constexpr uint32_t linkedShortStateMagic = 0x53525041u; // SRPA: Short, same 17-value layout.
constexpr uint32_t linkedBassStateMagic = 0x53525042u; // SRPB: Bass, same 17-value layout.
constexpr size_t legacyStateSize = 40, biasedStateSize = 44, focusedStateSize = 56;
constexpr size_t protectedStateSize = 68;
constexpr size_t linkedStateSize = 72;
void writeLittleEndian(uint8_t *destination, uint32_t value) noexcept
{
    for (int n = 0; n < 4; ++n)
        destination[n] = static_cast<uint8_t>(value >> (8 * n));
}
uint32_t readLittleEndian(const uint8_t *source) noexcept
{
    uint32_t value = 0;
    for (int n = 0; n < 4; ++n)
        value |= static_cast<uint32_t>(source[n]) << (8 * n);
    return value;
}
bool validStateValues(const std::array<float, 17> &values) noexcept
{
    for (size_t n = 0; n < 8; ++n)
        if (!std::isfinite(values[n]) || values[n] < lower[n] || values[n] > upper[n])
            return false;
    for (size_t n = 9; n < 13; ++n)
        if (!std::isfinite(values[n]) || values[n] < lower[n - 1] || values[n] > upper[n - 1])
            return false;
    return values[5] < values[6] && (values[8] == 0 || values[8] == 1)
        && (values[13] == 0 || values[13] == 1)
        && std::isfinite(values[14]) && values[14] >= lower[12] && values[14] <= upper[12]
        && std::isfinite(values[15]) && values[15] >= lower[13] && values[15] <= upper[13]
        && values[14] < values[15]
        && std::isfinite(values[16]) && values[16] >= lower[14] && values[16] <= upper[14];
}
} // namespace
SpectralProcessor::SpectralProcessor(AnalysisMode selectedMode) : analysisMode(selectedMode)
{
    for (size_t n = 0; n < 8; ++n)
    {
        const float defaultValue = analysisMode == AnalysisMode::bassLong && n == 5 ? 20.0f
                                 : analysisMode == AnalysisMode::bassLong && n == 6 ? 1000.0f : initial[n];
        addParameter(controls[n] =
                         new juce::AudioParameterFloat(ids[n], names[n], lower[n], upper[n], defaultValue));
    }
    addParameter(deltaControl = new juce::AudioParameterBool("delta", "Delta (removed signal)", false));
    // Append after Delta to retain every pre-existing host parameter index.
    addParameter(controls[8] = new juce::AudioParameterFloat(ids[8], names[8], lower[8], upper[8], initial[8]));
    for (size_t n = 9; n < 12; ++n)
    {
        juce::NormalisableRange<float> range(lower[n], upper[n], n == 9 ? 1.0f : .01f);
        if (n == 9)
            range.setSkewForCentre(1000);
        addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], range, initial[n]));
    }
    // Append after the complete legacy 13-parameter host sequence.
    addParameter(protectControl = new juce::AudioParameterBool("protectEnabled", "Protect frequency band", false));
    for (size_t n = 12; n < 14; ++n)
        addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], lower[n], upper[n], initial[n]));
    addParameter(controls[14] = new juce::AudioParameterFloat(ids[14], names[14],
        juce::NormalisableRange<float>(lower[14], upper[14], .1f), initial[14]));
    audioTargets = settings();
}
SpectralProcessor::Settings SpectralProcessor::settings() const noexcept
{
    return {controls[0]->get(), controls[1]->get(), controls[2]->get(),
            controls[3]->get(), controls[4]->get(), controls[5]->get(),
            controls[6]->get(), controls[7]->get(), deltaControl->get(), controls[8]->get(),
            controls[9]->get(), controls[10]->get(), controls[11]->get(), protectControl->get(),
            controls[12]->get(), controls[13]->get(), controls[14]->get()};
}
SpectralProcessor::ScopedParameterGroup::ScopedParameterGroup(SpectralProcessor& effect) noexcept
    : sequence(effect.parameterSequence)
{
    auto prior = sequence.load();
    entered = !(prior & 1u) && sequence.compare_exchange_strong(prior, prior + 1);
}
SpectralProcessor::ScopedParameterGroup::~ScopedParameterGroup()
{
    if (entered) ++sequence;
}
const SpectralProcessor::Settings& SpectralProcessor::blockSettings() noexcept
{
    // The sequence and JUCE float/bool parameter accesses are sequentially
    // consistent. Take at most one snapshot. Even if the UI stalls in a host
    // callback, keep processing the previous targets and advancing envelopes.
    const auto before = parameterSequence.load();
    if (!(before & 1u))
    {
        const auto candidate = settings();
        if (before == parameterSequence.load()) audioTargets = candidate;
    }
    return audioTargets;
}
SpectralProcessor::Tuning SpectralProcessor::tuning() const noexcept
{
    Tuning result;
    for (size_t n = 0; n < result.values.size(); ++n)
        result.values[n] = controls[n < 7 ? n : n + 1]->get();
    result.protect = protectControl->get();
    return result;
}
bool SpectralProcessor::validTuning(const Tuning& value) noexcept
{
    for (size_t n = 0; n < value.values.size(); ++n)
    {
        const auto index = n < 7 ? n : n + 1;
        if (!std::isfinite(value.values[n]) || value.values[n] < lower[index] || value.values[n] > upper[index]) return false;
    }
    return value.values[5] < value.values[6] && value.values[11] < value.values[12];
}
void SpectralProcessor::initialiseTuningComparison()
{
    if (tuningBanksInitialised) return;
    tuningBanks.fill(tuning()); tuningBank = 0; tuningBanksInitialised = true;
}
int SpectralProcessor::tuningComparisonSelection()
{
    initialiseTuningComparison(); return tuningBank;
}
bool SpectralProcessor::selectTuningComparison(int bank)
{
    if (bank < 0 || bank > 1) return false;
    initialiseTuningComparison();
    if (bank == tuningBank) return true;
    const auto current = tuning();
    const auto& next = tuningBanks[size_t(bank)];
    if (!validTuning(current) || !validTuning(next)) return false;
    const ScopedParameterGroup group(*this);
    if (!group) return false;
    const auto write = [this, &next](size_t n)
    {
        auto* parameter = controls[n < 7 ? n : n + 1];
        if (parameter->get() == next.values[n]) return;
        parameter->beginChangeGesture();
        parameter->setValueNotifyingHost(parameter->convertTo0to1(next.values[n]));
        parameter->endChangeGesture();
    };
    // Keep both frequency ranges ordered, as with the existing ASR loader.
    const bool highFirst = next.values[5] >= current.values[6];
    write(highFirst ? 6 : 5); write(highFirst ? 5 : 6);
    const bool protectHighFirst = next.values[11] >= current.values[12];
    write(protectHighFirst ? 12 : 11); write(protectHighFirst ? 11 : 12);
    for (size_t n = 0; n < next.values.size(); ++n)
        if (n != 5 && n != 6 && n != 11 && n != 12) write(n);
    protectControl->beginChangeGesture();
    protectControl->setValueNotifyingHost(next.protect ? 1.0f : 0.0f);
    protectControl->endChangeGesture();
    tuningBanks[size_t(tuningBank)] = current; tuningBank = bank;
    overwrittenTuning.reset();
    return true;
}
bool SpectralProcessor::tuningComparisonDiffers()
{
    initialiseTuningComparison();
    return tuning() != tuningBanks[size_t(1 - tuningBank)];
}
bool SpectralProcessor::copyTuningComparison()
{
    initialiseTuningComparison();
    const auto current = tuning();
    if (!validTuning(current)) return false;
    auto& other = tuningBanks[size_t(1 - tuningBank)];
    if (other == current) return true;
    overwrittenTuning = other;
    other = current;
    return true;
}
bool SpectralProcessor::undoTuningCopy() noexcept
{
    if (!overwrittenTuning) return false;
    tuningBanks[size_t(1 - tuningBank)] = *overwrittenTuning;
    overwrittenTuning.reset();
    return true;
}
double SpectralProcessor::focusSensitivityDb(double hz, float center, float width, float gain) noexcept
{
    if (!std::isfinite(hz) || hz <= 0 || !std::isfinite(center) || center < lower[9] || center > upper[9] ||
        !std::isfinite(width) || width < lower[10] || width > upper[10] ||
        !std::isfinite(gain) || gain < lower[11] || gain > upper[11])
        return std::numeric_limits<double>::quiet_NaN();
    const double distance = std::log2(hz / double(center)) / double(width);
    return double(gain) * std::exp(-4.0 * std::log(2.0) * distance * distance);
}
bool SpectralProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!std::isfinite(value))
        return false;
    if (id == "delta" || id == "protectEnabled")
    {
        if (value != 0 && value != 1)
            return false;
        *(id == "delta" ? deltaControl : protectControl) = value == 1;
        return true;
    }
    for (size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n])
                return false;
            if ((n == 5 && value >= controls[6]->get()) || (n == 6 && value <= controls[5]->get()))
                return false;
            if ((n == 12 && value >= controls[13]->get()) || (n == 13 && value <= controls[12]->get()))
                return false;
            *controls[n] = value;
            return true;
        }
    return false;
}
void SpectralProcessor::clearHistory() noexcept
{
    for (auto &c : input)
        std::fill(c.begin(), c.end(), 0.0f);
    for (auto &c : output)
        std::fill(c.begin(), c.end(), 0.0f);
    for (auto &c : spectrum)
        std::fill(c.begin(), c.end(), 0.0);
    std::fill(power.begin(), power.end(), 0.0f);
    std::fill(target.begin(), target.end(), 0.0f);
    std::fill(envelope.begin(), envelope.end(), 0.0f);
    for (auto& c : channelPower) std::fill(c.begin(), c.end(), 0.0f);
    for (auto& c : channelEnvelope) std::fill(c.begin(), c.end(), 0.0f);
    channelEnvelopesActive = false;
    position = hopCount = 0;
    observedCut.store(0, std::memory_order_relaxed);
    for (auto& value : displayCut) value.store(0, std::memory_order_relaxed);
    displayFrames.store(0, std::memory_order_relaxed);
}
void SpectralProcessor::reset()
{
    clearHistory();
    const auto& s = blockSettings();
    mixSmoothing.setCurrentAndTargetValue(s.mix);
    deltaSmoothing.setCurrentAndTargetValue(s.delta ? 1.0f : 0.0f);
}
int SpectralProcessor::fftSizeForSampleRate(double sampleRate, AnalysisMode selectedMode) noexcept
{
    if (!validSampleRate(sampleRate)) return 0;
    if (selectedMode == AnalysisMode::shortWindow)
        return fftSizeForSampleRate(sampleRate, AnalysisMode::standard) / 2;
    if (selectedMode == AnalysisMode::bassLong)
        return 4 * fftSizeForSampleRate(sampleRate, AnalysisMode::standard);
    if (selectedMode != AnalysisMode::standard) return 0;
    if (sampleRate <= 48000) return fftSize;
    if (sampleRate <= 96000) return 4096;
    if (sampleRate <= 192000) return 8192;
    return 16384;
}
void SpectralProcessor::prepareToPlay(double sampleRate, int)
{
    ready = false;
    displayRate.store(0, std::memory_order_relaxed);
    rate = sampleRate;
    measuredLatency = 0;
    const int selectedSize = fftSizeForSampleRate(rate, analysisMode);
    if (!selectedSize)
    {
        setLatencySamples(0);
        return;
    }
    activeFftSize = selectedSize; activeHopSize = selectedSize / 4; activeBins = selectedSize / 2 + 1;
    try
    {
        window.resize(size_t(activeFftSize));
        const int order = std::countr_zero(unsigned(activeFftSize));
        fftPermutation.assign(size_t(2 + (1 << (order / 2))), 0);
        fftTable.assign(size_t(activeFftSize / 2), 0.0);
        for (auto& c : input) c.resize(size_t(activeFftSize));
        for (auto& c : output) c.resize(size_t(activeFftSize));
        for (auto& c : spectrum) c.resize(size_t(activeFftSize));
        power.resize(size_t(activeBins)); target.resize(size_t(activeBins)); envelope.resize(size_t(activeBins));
        for (auto& c : channelPower) c.resize(size_t(activeBins));
        for (auto& c : channelEnvelope) c.resize(size_t(activeBins));
        frequencyOctaves.resize(size_t(activeBins)); frequencyWeights.resize(size_t(activeBins));
        displayMap.resize(size_t(activeBins));
    }
    catch (...)
    {
        setLatencySamples(0);
        return;
    }
    for (int n = 0; n < activeFftSize; ++n)
    {
        window[(size_t)n] = .5f - .5f * std::cos(juce::MathConstants<float>::twoPi * n / activeFftSize);
    }
    r8b::ooura_fft::rdftinit(activeFftSize, fftPermutation.data(), fftTable.data());
    const double top = std::min(20000.0, rate / 2);
    for (int k = 0; k < activeBins; ++k)
    {
        const double hz = k * rate / activeFftSize;
        frequencyOctaves[size_t(k)] = k > 0 ? float(std::log2(hz / 1000)) : 0;
        displayMap[size_t(k)] = hz < 20 || hz > top ? -1 : std::clamp(int(std::log(hz / 20) / std::log(top / 20) * displayBands), 0, displayBands - 1);
    }
    std::fill(frequencyWeights.begin(), frequencyWeights.end(), 1.0f);
    cachedFrequencyBias = 0;
    cachedFocusHz = initial[9];
    cachedFocusWidthOct = initial[10];
    cachedFocusGainDb = initial[11];
    cachedWeightStart = cachedWeightEnd = 0;
    clearHistory();
    // Measure the complete streaming path, including startup padding and output scheduling.
    // Do not infer latency from FFT size or from a nominal overlap formula.
    auto neutral = blockSettings();
    neutral.depth = 0;
    neutral.mix = 1;
    neutral.delta = false;
    float peak = 0, otherEnergy = 0;
    for (int n = 0; n < 3 * activeFftSize; ++n)
    {
        const auto y = sample(n == 0 ? 1.0f : 0.0f, 0, neutral, 1, 0)[0];
        if (std::abs(y) > peak)
        {
            otherEnergy += peak * peak;
            peak = std::abs(y);
            measuredLatency = n;
        }
        else
            otherEnergy += y * y;
    }
    ready = std::abs(peak - 1) < 0.00002f && otherEnergy < 1.0e-9f && measuredLatency == activeFftSize;
    setLatencySamples(ready ? measuredLatency : 0);
    clearHistory();
    displayRate.store(ready ? float(rate) : 0, std::memory_order_relaxed);
    const auto& s = blockSettings();
    mixSmoothing.reset(rate, .02);
    mixSmoothing.setCurrentAndTargetValue(s.mix);
    deltaSmoothing.reset(rate, .02);
    deltaSmoothing.setCurrentAndTargetValue(s.delta ? 1.0f : 0.0f);
}
void SpectralProcessor::frame(const Settings &s) noexcept
{
    const bool detectionEnabled = s.depth != 0 && s.maxCut != 0 && s.low < s.high;
    const bool independent = s.stereoLink < 100;
    if (independent && !channelEnvelopesActive)
    {
        for (auto& e : channelEnvelope) std::copy(envelope.begin(), envelope.end(), e.begin());
        channelEnvelopesActive = true;
    }
    const auto overlap = [&](size_t c, const auto& windowedSample) noexcept
    {
        // Four periodically shifted Hann windows have a squared sum of 3/2.
        auto& out = output[c];
        const int firstLength = activeFftSize - position;
        const auto accumulate = [&](int n, int index) noexcept
        {
            out[size_t(index)] += windowedSample(n, index) * window[size_t(n)] * (2.0f / 3.0f);
        };
        for (int n = 0; n < firstLength; ++n) accumulate(n, position + n);
        for (int n = firstLength; n < activeFftSize; ++n) accumulate(n, n - firstLength);
    };
    const auto overlapUnchanged = [&]() noexcept
    {
        // With a unity mask the inverse would return this windowed input.
        // Keep adding each frame to the same ring, including during a release.
        for (size_t c = 0; c < 2; ++c)
            overlap(c, [&](int n, int index) noexcept { return input[c][size_t(index)] * window[size_t(n)]; });
    };
    const auto publish = [&](const std::array<float, displayBands>& latestCut, float maxCut) noexcept
    {
        for (size_t n = 0; n < latestCut.size(); ++n) displayCut[n].store(latestCut[n], std::memory_order_relaxed);
        displayFrames.fetch_add(1, std::memory_order_relaxed);
        observedCut.store(std::max(observedCut.load(std::memory_order_relaxed), maxCut),
                          std::memory_order_relaxed);
    };
    if (!detectionEnabled)
    {
        const auto clear = [](const auto& cuts) noexcept
        {
            return std::all_of(cuts.begin(), cuts.end(), [](float cut) { return cut == 0.0f; });
        };
        const bool unity = channelEnvelopesActive ? clear(channelEnvelope[0]) && clear(channelEnvelope[1]) : clear(envelope);
        if (unity)
        {
            publish({}, 0);
            overlapUnchanged();
            return;
        }
    }
    const bool weighted = s.frequencyBias != 0 || s.focusGainDb != 0;
    if (weighted && detectionEnabled)
    {
        // The detector compares float Hz against the user bounds. Cover a
        // whole extra bin at either edge so float rounding cannot expose an
        // uncached weight; leave the detector's comparisons untouched.
        const int start = std::clamp(int(double(s.low) * activeFftSize / rate) - 1, 3, activeBins - 3);
        const int end = std::clamp(int(double(s.high) * activeFftSize / rate) + 2, start, activeBins - 3);
        if (start < cachedWeightStart || end > cachedWeightEnd || s.frequencyBias != cachedFrequencyBias
            || s.focusHz != cachedFocusHz || s.focusWidthOct != cachedFocusWidthOct || s.focusGainDb != cachedFocusGainDb)
        {
            for (int k = start; k < end; ++k)
            {
                if (s.focusGainDb == 0)
                    // Retain the original float expression for bias-only processing.
                    frequencyWeights[size_t(k)] = std::clamp(
                        std::pow(10.0f, s.frequencyBias * frequencyOctaves[size_t(k)] / 20.0f), .125f, 8.0f);
                else
                {
                    const double focusDb = focusSensitivityDb(k * rate / activeFftSize, s.focusHz,
                                                             s.focusWidthOct, s.focusGainDb);
                    const double sensitivityDb = s.frequencyBias * frequencyOctaves[size_t(k)] + focusDb;
                    frequencyWeights[size_t(k)] = float(std::clamp(std::pow(10.0, sensitivityDb / 20.0), .125, 8.0));
                }
            }
            cachedFrequencyBias = s.frequencyBias;
            cachedFocusHz = s.focusHz;
            cachedFocusWidthOct = s.focusWidthOct;
            cachedFocusGainDb = s.focusGainDb;
            cachedWeightStart = start;
            cachedWeightEnd = end;
        }
    }
    for (int c = 0; c < 2; ++c)
    {
        auto &f = spectrum[(size_t)c];
        const auto &in = input[(size_t)c];
        const int firstLength = activeFftSize - position;
        for (int n = 0; n < firstLength; ++n)
            f[size_t(n)] = in[size_t(position + n)] * window[size_t(n)];
        for (int n = firstLength; n < activeFftSize; ++n)
            f[size_t(n)] = in[size_t(n - firstLength)] * window[size_t(n)];
        r8b::ooura_fft::rdft(activeFftSize, 1, f.data(), fftPermutation.data(), fftTable.data());
    }
    // At zero link the two channel requests fully replace the shared request.
    const bool detectShared = detectionEnabled && s.stereoLink != 0;
    const bool detectChannels = detectionEnabled && independent;
    float largest = 0;
    std::array<float, 2> channelLargest{};
    for (int k = 0; detectionEnabled && k < activeBins; ++k)
    {
        // Sum powers, never waveforms: opposite-polarity stereo cannot cancel detection.
        const auto binPower = [this, k](const std::vector<double>& f) noexcept
        {
            // DC and Nyquist are separate real bins at 0 and 1. All other
            // positive-frequency bins are packed real/positive-sine pairs.
            const float real = float(f[size_t(k == activeFftSize / 2 ? 1 : 2 * k)]);
            const float imag = k > 0 && k < activeFftSize / 2 ? float(f[size_t(2 * k + 1)]) : 0.0f;
            return real * real + imag * imag;
        };
        const float leftPower = binPower(spectrum[0]), rightPower = binPower(spectrum[1]);
        if (detectShared)
        {
            power[(size_t)k] = .5f * (leftPower + rightPower);
            largest = std::max(largest, power[(size_t)k]);
        }
        if (detectChannels)
        {
            channelPower[0][size_t(k)] = leftPower;
            channelPower[1][size_t(k)] = rightPower;
            channelLargest[0] = std::max(channelLargest[0], leftPower);
            channelLargest[1] = std::max(channelLargest[1], rightPower);
        }
    }
    const float floor = std::max(1.0e-18f, largest * 1.0e-10f);
    const float attack = std::exp((float)(-activeHopSize / (rate * s.attack * .001)));
    const float release = std::exp((float)(-activeHopSize / (rate * s.release * .001)));
    const auto advanceCut = [&](float prior, float wanted) noexcept
    {
        const float coefficient = wanted > prior ? attack : release;
        const float cut = std::min(s.maxCut, coefficient * prior + (1 - coefficient) * wanted);
        // With the detector disabled, its target is zero. Drain existing cuts
        // with the current release time, then settle below float gain resolution.
        return !detectionEnabled && cut < 2.0e-7f ? 0.0f : cut;
    };
    for (int k = 0; detectShared && k < activeBins; ++k)
    {
        const double binHz = k * rate / activeFftSize;
        const float hz = float(binHz);
        float wanted = 0;
        // Protection addresses FFT bin centres, not a hard continuous-frequency
        // notch. Keep the old envelope/history and release towards this zero target.
        const bool protectedBin = s.protectEnabled && s.protectLowHz < s.protectHighHz
            && binHz >= s.protectLowHz && binHz <= s.protectHighHz;
        if (!protectedBin && k > 2 && k < activeBins - 3 && hz >= s.low && hz <= s.high &&
            power[(size_t)k] > floor)
        {
            const float baseline = neighborhoodBaseline(power, k, activeBins, floor);
            const float excessDb = 10.0f * std::log10(std::max(floor, power[(size_t)k]) / baseline);
            if (!weighted)
                wanted = std::min(s.maxCut, s.depth * std::max(0.0f, excessDb - s.threshold));
            else
            {
                // User sensitivity emphasis, not learned resonance classification or an EQ gain.
                wanted = std::min(s.maxCut, s.depth * std::max(0.0f, excessDb - s.threshold) *
                                             frequencyWeights[size_t(k)]);
            }
        }
        target[(size_t)k] = wanted;
    }
    float maxCut = 0;
    std::array<float, displayBands> latestCut{};
    if (!channelEnvelopesActive)
    {
        // The never-unlinked path retains the old arithmetic and shared history.
        for (int k = 0; k < activeBins; ++k)
        {
            const float wanted = detectShared ? target[(size_t)k] : 0.f;
            auto &e = envelope[(size_t)k];
            e = advanceCut(e, wanted);
            maxCut = std::max(maxCut, e);
            const int band = displayMap[size_t(k)];
            if (band >= 0) latestCut[size_t(band)] = std::max(latestCut[size_t(band)], e);
            // An exactly zero envelope means unity gain. Still update history and
            // reduction observations above; only skip the redundant gain arithmetic.
            if (e == 0.0f) continue;
            const float gain = std::pow(10.0f, -e / 20.0f);
            for (auto &f : spectrum)
            {
                f[size_t(k == activeFftSize / 2 ? 1 : 2 * k)] *= gain;
                if (k > 0 && k < activeFftSize / 2)
                    f[size_t(2 * k + 1)] *= gain;
            }
        }
    }
    else
    {
        const float independentAmount = 1.0f - s.stereoLink / 100.0f;
        for (size_t c = 0; c < 2; ++c)
        {
            const float channelFloor = std::max(1.0e-18f, channelLargest[c] * 1.0e-10f);
            auto& f = spectrum[c];
            for (int k = 0; k < activeBins; ++k)
            {
                float wanted = detectShared ? target[size_t(k)] : 0.f;
                if (detectChannels)
                {
                    float ownWanted = 0;
                    const double binHz = k * rate / activeFftSize;
                    const float hz = float(binHz);
                    const bool protectedBin = s.protectEnabled && s.protectLowHz < s.protectHighHz
                        && binHz >= s.protectLowHz && binHz <= s.protectHighHz;
                    if (!protectedBin && k > 2 && k < activeBins - 3 && hz >= s.low && hz <= s.high
                        && channelPower[c][size_t(k)] > channelFloor)
                    {
                        const float baseline = neighborhoodBaseline(channelPower[c], k, activeBins, channelFloor);
                        const float excessDb = 10.0f * std::log10(std::max(channelFloor, channelPower[c][size_t(k)]) / baseline);
                        ownWanted = !weighted ? std::min(s.maxCut, s.depth * std::max(0.0f, excessDb - s.threshold))
                            : std::min(s.maxCut, s.depth * std::max(0.0f, excessDb - s.threshold) * frequencyWeights[size_t(k)]);
                    }
                    // Blend requested CUT in dB, before each channel's existing
                    // attack/release. Zero link is exactly its independent target.
                    wanted = s.stereoLink == 0 ? ownWanted : wanted + independentAmount * (ownWanted - wanted);
                }
                auto& e = channelEnvelope[c][size_t(k)];
                e = advanceCut(e, wanted);
                maxCut = std::max(maxCut, e);
                const int band = displayMap[size_t(k)];
                if (band >= 0) latestCut[size_t(band)] = std::max(latestCut[size_t(band)], e);
                if (e == 0.0f) continue;
                const float gain = std::pow(10.0f, -e / 20.0f);
                f[size_t(k == activeFftSize / 2 ? 1 : 2 * k)] *= gain;
                if (k > 0 && k < activeFftSize / 2) f[size_t(2 * k + 1)] *= gain;
            }
        }
    }
    publish(latestCut, maxCut);
    if (maxCut == 0.0f)
    {
        overlapUnchanged();
        return;
    }
    for (size_t c = 0; c < 2; ++c)
    {
        auto& f = spectrum[c];
        r8b::ooura_fft::rdft(activeFftSize, -1, f.data(), fftPermutation.data(), fftTable.data());
        // Ooura's real inverse is unnormalized, with scale N/2.
        overlap(c, [&](int n, int) noexcept { return float(f[size_t(n)] * (2.0 / activeFftSize)); });
    }
}
std::array<float, 2> SpectralProcessor::sample(float left, float right, const Settings &s, float mix,
                                               float delta) noexcept
{
    std::array<float, 2> result{}, values{left, right};
    for (int c = 0; c < 2; ++c)
    {
        // The FFT input ring already provides the full-window dry delay.
        auto &in = input[(size_t)c][(size_t)position];
        const float delayed = in;
        in = values[(size_t)c];
        const float wet = output[(size_t)c][(size_t)position];
        output[(size_t)c][(size_t)position] = 0;
        const float removed = delayed - wet;
        const float normal = delayed - mix * removed;
        // Delta monitors the fully removed component independently of dry/wet mix.
        result[(size_t)c] = normal + delta * (removed - normal);
    }
    if (++position == activeFftSize)
        position = 0;
    if (++hopCount == activeHopSize)
    {
        hopCount = 0;
        frame(s);
    }
    return result;
}
void SpectralProcessor::processBlock(juce::AudioBuffer<float> &b, juce::MidiBuffer &midi)
{
    juce::ScopedNoDenormals noDenormals;
    midi.clear();
    if (!ready || b.getNumChannels() != 2)
    {
        b.clear();
        return;
    }
    const auto& s = blockSettings();
    mixSmoothing.setTargetValue(s.mix);
    deltaSmoothing.setTargetValue(s.delta ? 1.0f : 0.0f);
    auto *left = b.getWritePointer(0);
    auto *right = b.getWritePointer(1);
    for (int n = 0; n < b.getNumSamples(); ++n)
    {
        const auto y = sample(std::isfinite(left[n]) ? left[n] : 0, std::isfinite(right[n]) ? right[n] : 0, s,
                              mixSmoothing.getNextValue(), deltaSmoothing.getNextValue());
        left[n] = y[0];
        right[n] = y[1];
    }
}
SpectralProcessor::ReductionDisplay SpectralProcessor::reductionDisplay() const noexcept
{
    ReductionDisplay result;
    result.sampleRate = displayRate.load(std::memory_order_relaxed);
    result.frames = displayFrames.load(std::memory_order_relaxed);
    for (size_t n = 0; n < result.cutDb.size(); ++n) result.cutDb[n] = displayCut[n].load(std::memory_order_relaxed);
    return result;
}
void SpectralProcessor::getStateInformation(juce::MemoryBlock &destination)
{
    stateSaved = false;
    destination.reset();
    std::array<float, 17> values{};
    for (size_t n = 0; n < 8; ++n)
        values[n] = controls[n]->get();
    values[8] = deltaControl->get() ? 1.0f : 0.0f;
    for (size_t n = 9; n < 13; ++n)
        values[n] = controls[n - 1]->get();
    values[13] = protectControl->get() ? 1.0f : 0.0f;
    values[14] = controls[12]->get(); values[15] = controls[13]->get();
    values[16] = controls[14]->get();
    if (!validStateValues(values))
        return;
    if (values[16] != initial[14])
    {
        destination.setSize(linkedStateSize);
        auto* bytes = static_cast<uint8_t*>(destination.getData());
        writeLittleEndian(bytes, analysisMode == AnalysisMode::bassLong ? linkedBassStateMagic
            : analysisMode == AnalysisMode::shortWindow ? linkedShortStateMagic : linkedStateMagic);
        for (size_t n = 0; n < values.size(); ++n)
            writeLittleEndian(bytes + 4 + 4 * n, std::bit_cast<uint32_t>(values[n]));
        stateSaved = true;
        return;
    }
    if (values[13] != 0 || values[14] != initial[12] || values[15] != initial[13])
    {
        destination.setSize(protectedStateSize);
        auto* bytes = static_cast<uint8_t*>(destination.getData());
        writeLittleEndian(bytes, analysisMode == AnalysisMode::bassLong ? protectedBassStateMagic
            : analysisMode == AnalysisMode::shortWindow ? protectedShortStateMagic : protectedStateMagic);
        for (size_t n = 0; n < 16; ++n)
            writeLittleEndian(bytes + 4 + 4 * n, std::bit_cast<uint32_t>(values[n]));
        stateSaved = true;
        return;
    }
    if (analysisMode == AnalysisMode::shortWindow || analysisMode == AnalysisMode::bassLong)
    {
        destination.setSize(focusedStateSize);
        auto *bytes = static_cast<uint8_t *>(destination.getData());
        writeLittleEndian(bytes, analysisMode == AnalysisMode::bassLong ? bassStateMagic : shortStateMagic);
        for (size_t n = 0; n < 13; ++n)
            writeLittleEndian(bytes + 4 + 4 * n, std::bit_cast<uint32_t>(values[n]));
        stateSaved = true;
        return;
    }
    const bool focusDefault = values[10] == initial[9] && values[11] == initial[10] && values[12] == initial[11];
    const bool legacy = values[9] == 0 && focusDefault;
    const size_t valueCount = legacy ? 9 : focusDefault ? 10 : 13;
    destination.setSize(legacy ? legacyStateSize : focusDefault ? biasedStateSize : focusedStateSize);
    auto *bytes = static_cast<uint8_t *>(destination.getData());
    writeLittleEndian(bytes, legacy ? legacyStateMagic : focusDefault ? biasedStateMagic : focusedStateMagic);
    for (size_t n = 0; n < valueCount; ++n)
        writeLittleEndian(bytes + 4 + 4 * n, std::bit_cast<uint32_t>(values[n]));
    stateSaved = true;
}
void SpectralProcessor::setStateInformation(const void *data, int size)
{
    stateAccepted = false;
    if (!data || (size != static_cast<int>(legacyStateSize) && size != static_cast<int>(biasedStateSize) &&
                  size != static_cast<int>(focusedStateSize) && size != static_cast<int>(protectedStateSize) &&
                  size != static_cast<int>(linkedStateSize)))
        return;
    const auto *bytes = static_cast<const uint8_t *>(data);
    const auto magic = readLittleEndian(bytes);
    const bool legacy = magic == legacyStateMagic && size == static_cast<int>(legacyStateSize);
    const bool biased = magic == biasedStateMagic && size == static_cast<int>(biasedStateSize);
    const bool focused = magic == focusedStateMagic && size == static_cast<int>(focusedStateSize);
    const bool shortState = magic == shortStateMagic && size == static_cast<int>(focusedStateSize);
    const bool bassState = magic == bassStateMagic && size == static_cast<int>(focusedStateSize);
    const bool protectedStandard = magic == protectedStateMagic && size == static_cast<int>(protectedStateSize);
    const bool protectedShort = magic == protectedShortStateMagic && size == static_cast<int>(protectedStateSize);
    const bool protectedBass = magic == protectedBassStateMagic && size == static_cast<int>(protectedStateSize);
    const bool linkedStandard = magic == linkedStateMagic && size == static_cast<int>(linkedStateSize);
    const bool linkedShort = magic == linkedShortStateMagic && size == static_cast<int>(linkedStateSize);
    const bool linkedBass = magic == linkedBassStateMagic && size == static_cast<int>(linkedStateSize);
    if (analysisMode == AnalysisMode::bassLong ? (!bassState && !protectedBass && !linkedBass)
        : analysisMode == AnalysisMode::shortWindow ? (!shortState && !protectedShort && !linkedShort)
        : (!legacy && !biased && !focused && !protectedStandard && !linkedStandard))
        return;
    std::array<float, 17> values{}; // Old states also reset protection and stereo link to their defaults.
    values[10] = initial[9];
    values[11] = initial[10];
    values[12] = initial[11];
    values[14] = initial[12]; values[15] = initial[13];
    values[16] = initial[14];
    const size_t valueCount = legacy ? 9 : biased ? 10 : (linkedStandard || linkedShort || linkedBass) ? 17
        : (protectedStandard || protectedShort || protectedBass) ? 16 : 13;
    for (size_t n = 0; n < valueCount; ++n)
        values[n] = std::bit_cast<float>(readLittleEndian(bytes + 4 + 4 * n));
    if (!validStateValues(values))
        return;
    const ScopedParameterGroup group(*this);
    if (!group) return;
    for (size_t n = 0; n < 8; ++n)
        *controls[n] = values[n];
    *deltaControl = values[8] == 1;
    for (size_t n = 9; n < 13; ++n)
        *controls[n - 1] = values[n];
    *protectControl = values[13] == 1;
    *controls[12] = values[14]; *controls[13] = values[15];
    *controls[14] = values[16];
    tuningBanksInitialised = false;
    overwrittenTuning.reset();
    stateAccepted = true;
}
} // namespace aura
