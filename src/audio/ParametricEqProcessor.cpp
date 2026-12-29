#include "ParametricEqProcessor.h"
#include "LinearParametricEq.h"
#include "TuningComparisonState.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <functional>
#include <limits>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<float>::is_always_lock_free);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
namespace
{
constexpr std::array<const char *, 14> ids{"preamp", "band1Hz", "band1Gain", "band2Hz", "band2Gain",
    "band3Hz", "band3Gain", "band4Hz", "band4Gain", "band5Hz", "band5Gain", "band2Q", "band3Q", "band4Q"};
constexpr std::array<const char *, 14> names{"Preamp (dB)", "Low shelf (Hz)", "Low shelf (dB)",
    "Bell 1 (Hz)", "Bell 1 (dB)", "Bell 2 (Hz)", "Bell 2 (dB)", "Bell 3 (Hz)", "Bell 3 (dB)",
    "High shelf (Hz)", "High shelf (dB)", "Bell 1 Q", "Bell 2 Q", "Bell 3 Q"};
constexpr std::array<float, 14> lower{-24,20,-12,20,-12,20,-12,20,-12,20,-12,.3f,.3f,.3f};
constexpr std::array<float, 14> upper{0,20000,12,20000,12,20000,12,20000,12,20000,12,8,8,8};
constexpr std::array<float, 14> defaults{0,80,0,300,0,1000,0,3000,0,8000,0,1,1,1};
constexpr size_t stateSize = 4 + 14 * 4;
constexpr uint32_t magic = 0x31505145; // Bytes EQP1; the 1 is the format version.
bool validRate(double rate) noexcept { return ParametricEqKernel::validRate(rate); }
void writeLE(uint8_t *p, uint32_t v) noexcept
{
    for (int n = 0; n < 4; ++n) p[n] = static_cast<uint8_t>(v >> (8 * n));
}
uint32_t readLE(const uint8_t *p) noexcept
{
    uint32_t v = 0;
    for (int n = 0; n < 4; ++n) v |= uint32_t(p[n]) << (8 * n);
    return v;
}
bool validValues(const std::array<float, 14> &v) noexcept
{
    for (size_t n = 0; n < v.size(); ++n)
        if (!std::isfinite(v[n]) || v[n] < lower[n] || v[n] > upper[n]) return false;
    return true;
}
} // namespace
ParametricEqProcessor::ParametricEqProcessor(PhaseMode phase, bool preferShorterFir)
    : mode(phase), shortFir(phase == PhaseMode::linearPhase && preferShorterFir)
{
    for (size_t n = 0; n < controls.size(); ++n)
    {
        const bool frequency = n > 0 && n < 11 && n % 2 == 1;
        // Explicit UI precision also makes host normalized-float roundtrips
        // canonical, avoiding successive frequency ULP drift on state recall.
        juce::NormalisableRange<float> range(lower[n], upper[n], frequency ? 1.f : n >= 11 ? .001f : .01f);
        if (frequency) range.setSkewForCentre(1000);
        addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], range, defaults[n]));
    }
    setLatencySamples(0);
    if (mode == PhaseMode::linearPhase) linear = std::make_unique<LinearParametricEq>();
}
ParametricEqProcessor::~ParametricEqProcessor() { if (linear) linear->release(settings()); }
ParametricEqProcessor::Settings ParametricEqProcessor::settings() const noexcept
{
    Settings result;
    result.preampDb = controls[0]->get();
    for (size_t n = 0; n < result.bands.size(); ++n)
    {
        result.bands[n].frequencyHz = controls[1 + n * 2]->get();
        result.bands[n].gainDb = controls[2 + n * 2]->get();
        if (n > 0 && n < 4) result.bands[n].q = controls[10 + n]->get();
    }
    return result;
}
bool ParametricEqProcessor::valid(const Settings &v) noexcept
{
    return ParametricEqKernel::validSettings(v);
}
bool ParametricEqProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!std::isfinite(value)) return false;
    for (size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n]) return false;
            *controls[n] = value;
            return true;
        }
    return false;
}
ParametricEqProcessor::Coefficients ParametricEqProcessor::coefficients(const Band &b, double sr) noexcept
{
    return ParametricEqKernel::coefficients(b, sr);
}
double ParametricEqProcessor::responseDb(const Settings &v, double sr, double hz) noexcept
{
    return TargetResponse(v, sr).atHz(hz);
}
ParametricEqProcessor::TargetResponse::TargetResponse(const Settings& v, double sr) noexcept
{
    if (!valid(v) || !validRate(sr)) return;
    rate = sr;
    preampDb = v.preampDb;
    for (size_t i = 0; i < sections.size(); ++i) sections[i] = coefficients(v.bands[i], sr);
}
double ParametricEqProcessor::TargetResponse::atHz(double hz) const noexcept
{
    if (rate == 0 || !std::isfinite(hz) || hz < 0 || hz > rate * .5)
        return std::numeric_limits<double>::quiet_NaN();
    const auto z = std::polar(1., -juce::MathConstants<double>::twoPi * hz / rate);
    double result = preampDb;
    for (const auto& c : sections)
    {
        const auto h = (c.b0 + c.b1 * z + c.b2 * z * z) / (1. + c.a1 * z + c.a2 * z * z);
        result += 20 * std::log10(std::abs(h));
    }
    return result;
}
void ParametricEqProcessor::initialise(Bank &bank, const Settings &v) noexcept
{
    bank = {};
    bank.values = v;
    bank.gain = std::pow(10., double(v.preampDb) / 20.);
    // A zero-gain band is an exact identity. Keep active sections in order
    // and pack their histories the same way in both banks. The original
    // settings still identify a warm return and a preamp-only change.
    for (const auto& band : v.bands)
        if (band.gainDb != 0) bank.coefficients[bank.sectionCount++] = coefficients(band, rate);
}
void ParametricEqProcessor::releaseResources()
{
    if (linear) linear->release(settings());
    publishedRate.store(0, std::memory_order_release);
    rate = 0; banks = {}; active = 0; transitioning = false; fadePosition = 0;
    setLatencySamples(0);
}
void ParametricEqProcessor::prepareToPlay(double sr, int frames)
{
    releaseResources();
    if (!validRate(sr) || frames <= 0 || !valid(settings())
        || (mode != PhaseMode::minimumPhase && mode != PhaseMode::linearPhase)) return;
    if (linear)
    {
        const auto read = [](const void* context, Settings& values) noexcept
        {
            const auto& owner = *static_cast<const ParametricEqProcessor*>(context);
            const auto before = owner.linearRestoreRevision.load(std::memory_order_acquire);
            if (before & 1) return false;
            values = owner.settings();
            return before == owner.linearRestoreRevision.load(std::memory_order_acquire);
        };
        if (!linear->prepare(settings(), sr, this, read, shortFir)) return;
        rate = sr;
        setLatencySamples(int(linear->latencySamples()));
        publishedRate.store(sr, std::memory_order_release);
        return;
    }
    rate = sr;
    fadeLength = std::max(1, int(std::round(rate * .02)));
    reset();
    publishedRate.store(sr, std::memory_order_release);
}
void ParametricEqProcessor::reset()
{
    if (linear) { linear->reset(); return; }
    requested = settings();
    if (rate > 0 && valid(requested))
    {
        initialise(banks[0], requested); initialise(banks[1], requested);
    }
    else banks = {};
    active = 0; transitioning = false; fadePosition = 0;
}
void ParametricEqProcessor::beginTransition(const Settings &v, bool sourceJustProcessed) noexcept
{
    auto& destination = banks[size_t(1 - active)];
    const auto& source = banks[size_t(active)];
    if (v.bands == source.values.bands)
    {
        // The preamp precedes these unchanged linear sections. Their complete
        // histories therefore scale by the same gain ratio, at every stage.
        // Starting them cold would add a filter transient to a volume edit.
        destination = source;
        destination.values = v;
        destination.gain = std::pow(10., double(v.preampDb) / 20.);
        const double ratio = destination.gain / source.gain;
        for (auto& channel : destination.history)
            for (auto& history : channel)
            { history.z1 *= ratio; history.z2 *= ratio; }
    }
    // At the adoption boundary only, the old source has consumed this same
    // input sample. An exact queued return may preserve its complete history.
    else if (!sourceJustProcessed || destination.values != v) initialise(destination, v);
    fadePosition = 0; transitioning = true;
}
double ParametricEqProcessor::tick(Bank &bank, size_t ch, double x) noexcept
{
    x *= bank.gain;
    const auto section = [&](size_t n) noexcept
    {
        const auto &c = bank.coefficients[n];
        auto &h = bank.history[ch][n];
        // Transposed direct form II; independent test oracle uses direct form I.
        const double y = c.b0 * x + h.z1;
        h.z1 = c.b1 * x - c.a1 * y + h.z2;
        h.z2 = c.b2 * x - c.a2 * y;
        x = y;
    };
    // Keep a fixed loop bound for the full EQ, so the compiler can unroll it.
    if (bank.sectionCount == bank.coefficients.size())
        for (size_t n = 0; n < bank.coefficients.size(); ++n) section(n);
    else
        for (size_t n = 0; n < bank.sectionCount; ++n) section(n);
    if (!std::isfinite(x) || std::abs(x) > double(std::numeric_limits<float>::max()))
    {
        bank.history[ch] = {};
        return 0; // Boundary fault recovery, not normal gain limiting.
    }
    return x;
}
void ParametricEqProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &)
{
    juce::ScopedNoDenormals noDenormals;
    if (linear)
    {
        if (!isPrepared() || buffer.getNumChannels() != 2) { buffer.clear(); return; }
        linear->process(buffer.getWritePointer(0), buffer.getWritePointer(1), size_t(buffer.getNumSamples()));
        return;
    }
    const auto v = settings();
    if (rate <= 0 || buffer.getNumChannels() != 2 || !valid(v)) { buffer.clear(); return; }
    requested = v;
    if (!transitioning && requested != banks[size_t(active)].values) beginTransition(requested);
    const auto finiteInput = [&](size_t ch, double x) noexcept
    {
        if (std::isfinite(x)) return x;
        banks[0].history[ch] = {}; banks[1].history[ch] = {};
        return 0.;
    };
    const int frames = buffer.getNumSamples();
    if (!transitioning && frames > 0)
    {
        // The settings snapshot stays fixed for the block. A steady bank
        // can run by channel when neither output can overwrite the other input.
        const auto* left = buffer.getReadPointer(0);
        const auto* right = buffer.getReadPointer(1);
        const std::less<const float*> precedes;
        if (!precedes(right, left + frames) || !precedes(left, right + frames))
        {
            auto& bank = banks[size_t(active)];
            for (size_t ch = 0; ch < 2; ++ch)
            {
                auto* samples = buffer.getWritePointer(int(ch));
                for (int n = 0; n < frames; ++n)
                    samples[n] = float(tick(bank, ch, finiteInput(ch, samples[n])));
            }
            return;
        }
    }
    // Each bank keeps fixed poles for its entire lifetime. Crossfade weights are
    // bounded, and histories are reset before adoption. Interpolating stable
    // coefficient endpoints would not by itself establish LTV stability.
    // Retargets queue the latest snapshot until this 20 ms fade completes; the
    // next fade may therefore take up to another 20 ms. State settling can remain.
    for (int n = 0; n < frames; ++n)
    {
        const std::array<float, 2> input{buffer.getSample(0, n), buffer.getSample(1, n)};
        const double weight = transitioning ? double(fadePosition + 1) / fadeLength : 0;
        for (size_t ch = 0; ch < 2; ++ch)
        {
            const double x = finiteInput(ch, input[ch]);
            double y = tick(banks[size_t(active)], ch, x);
            if (transitioning) y = (1 - weight) * y + weight * tick(banks[size_t(1 - active)], ch, x);
            buffer.setSample(int(ch), n, float(y));
        }
        if (transitioning && ++fadePosition >= fadeLength)
        {
            active = 1 - active; transitioning = false;
            if (requested != banks[size_t(active)].values) beginTransition(requested, true);
        }
    }
}
double ParametricEqProcessor::getTailLengthSeconds() const
{
    if (linear) return isPrepared() ? double(linear->tapCount() - 1
        + linear->latencySamples() - linear->groupDelaySamples()) / preparedSampleRate() : 0;
    // A nonzero IIR has no strictly finite support. Do not advertise a finite
    // graph history even if a particular numerical decay is below audibility.
    return std::numeric_limits<double>::infinity();
}
ParametricEqProcessor::Tuning ParametricEqProcessor::tuningValues() const noexcept
{
    Tuning values{};
    for (size_t n = 0; n < values.size(); ++n) values[n] = controls[n]->get();
    return values;
}
void ParametricEqProcessor::initialiseTuningComparison()
{
    if (tuningBanksInitialised) return;
    tuningBanks.fill(tuningValues()); tuningBank = 0; tuningBanksInitialised = true;
}
int ParametricEqProcessor::tuningComparisonSelection()
{ initialiseTuningComparison(); return tuningBank; }
bool ParametricEqProcessor::tuningComparisonDiffers()
{ initialiseTuningComparison(); return tuningValues() != tuningBanks[size_t(1 - tuningBank)]; }
void ParametricEqProcessor::applyTuningValues(const Tuning& values)
{
    if (linear) linearRestoreRevision.fetch_add(1, std::memory_order_acq_rel);
    for (size_t n = 0; n < values.size(); ++n) *controls[n] = values[n];
    if (linear) linearRestoreRevision.fetch_add(1, std::memory_order_release);
}
bool ParametricEqProcessor::selectTuningComparison(int selection)
{
    if (selection < 0 || selection > 1) return false;
    initialiseTuningComparison();
    if (selection == tuningBank) return true;
    const auto current = tuningValues(), target = tuningBanks[size_t(selection)];
    if (!validValues(current) || !validValues(target)) return false;
    tuningBanks[size_t(tuningBank)] = current;
    applyTuningValues(target); tuningBank = selection;
    return true;
}
void ParametricEqProcessor::copyTuningComparison()
{
    initialiseTuningComparison(); const auto current = tuningValues();
    if (validValues(current)) tuningBanks.fill(current);
}
bool ParametricEqProcessor::copyTuningFrom(const ParametricEqProcessor& source)
{
    if (isPrepared()) return false;
    const auto current = source.tuningValues();
    const auto saved = source.tuningBanksInitialised
        ? source.tuningBanks : std::array<Tuning, 2>{current, current};
    if (!validValues(current) || !validValues(saved[0]) || !validValues(saved[1])) return false;
    applyTuningValues(current);
    tuningBanks = saved;
    tuningBank = source.tuningBank;
    tuningBanksInitialised = true;
    return true;
}
void ParametricEqProcessor::getCurrentProfileState(juce::MemoryBlock& destination)
{
    stateSaved = false; destination.reset();
    // A prepared save may describe only the fully applied requested tuning.
    // Released/unprepared owners may save a valid requested draft instead.
    if (linear && ((linearRestoreRevision.load(std::memory_order_acquire) & 1)
        || (isPrepared() && !linear->requestedIsAudible(settings())))) return;
    stateSaved = writeProfileTargets(destination);
}
bool ParametricEqProcessor::writeProfileTargets(juce::MemoryBlock& destination) const
{
    destination.reset();
    const auto revision = linearRestoreRevision.load(std::memory_order_acquire);
    if (revision & 1) return false;
    const auto values = tuningValues();
    if (revision != linearRestoreRevision.load(std::memory_order_acquire) || !validValues(values)) return false;
    destination.setSize(stateSize);
    auto* bytes = static_cast<uint8_t*>(destination.getData());
    writeLE(bytes, magic);
    for (size_t n = 0; n < values.size(); ++n) writeLE(bytes + 4 + 4 * n, std::bit_cast<uint32_t>(values[n]));
    return true;
}
void ParametricEqProcessor::getStateInformation(juce::MemoryBlock& destination)
{
    getCurrentProfileState(destination);
    if (!stateSaved || !tuningBanksInitialised) return;
    const auto current = tuningValues();
    if (tuningBank == 0 && tuningBanks[1] == current) return;
    auto snapshot = tuningBanks; snapshot[size_t(tuningBank)] = current;
    comparison_state::Banks<stateSize> payloads{};
    for (size_t bank = 0; bank < snapshot.size(); ++bank)
    {
        if (!validValues(snapshot[bank])) { destination.reset(); stateSaved = false; return; }
        writeLE(payloads[bank].data(), magic);
        for (size_t n = 0; n < snapshot[bank].size(); ++n)
            writeLE(payloads[bank].data() + 4 + 4 * n, std::bit_cast<uint32_t>(snapshot[bank][n]));
    }
    const auto bytes = comparison_state::encode<stateSize>("EQB1", tuningBank, payloads);
    destination.replaceAll(bytes.data(), bytes.size());
}
bool ParametricEqProcessor::applyProfileTargets(const void* data, int size)
{
    stateAccepted = false; EqSettings checked;
    if (size < 0 || !ParametricEqKernel::decodeState(data, size_t(size), checked)) return false;
    const auto* bytes = static_cast<const uint8_t*>(data); Tuning values{};
    for (size_t n = 0; n < values.size(); ++n) values[n] = std::bit_cast<float>(readLE(bytes + 4 + 4 * n));
    applyTuningValues(values); stateAccepted = true; return true;
}
void ParametricEqProcessor::setStateInformation(const void* data, int size)
{
    stateAccepted = false;
    if (!data || size < 0) return;
    comparison_state::Banks<stateSize> payloads{}; int selected = 0;
    if (size == int(stateSize))
    {
        EqSettings checked;
        if (!ParametricEqKernel::decodeState(data, size_t(size), checked)) return;
        std::copy_n(static_cast<const uint8_t*>(data), stateSize, payloads[0].begin()); payloads[1] = payloads[0];
    }
    else if (!comparison_state::decode<stateSize>(data, size_t(size), "EQB1", payloads, selected)) return;
    std::array<Tuning, 2> candidate{};
    for (size_t bank = 0; bank < candidate.size(); ++bank)
    {
        EqSettings checked;
        if (!ParametricEqKernel::decodeState(payloads[bank].data(), stateSize, checked)) return;
        for (size_t n = 0; n < candidate[bank].size(); ++n)
            candidate[bank][n] = std::bit_cast<float>(readLE(payloads[bank].data() + 4 + 4 * n));
    }
    applyTuningValues(candidate[size_t(selected)]);
    tuningBanks = candidate; tuningBank = selected; tuningBanksInitialised = true; stateAccepted = true;
}
bool ParametricEqProcessor::linearEditPending() const noexcept
{ return linear && ((isPrepared() && (linearRestoreRevision.load(std::memory_order_acquire) & 1)) || linear->pending(settings())); }
bool ParametricEqProcessor::linearRequestedIsAudible() const noexcept
{ return linear && isPrepared() && !(linearRestoreRevision.load(std::memory_order_acquire) & 1) && linear->requestedIsAudible(settings()); }
bool ParametricEqProcessor::linearEditCancelledOnRelease() const noexcept { return linear && linear->cancelledOnRelease(); }
void ParametricEqProcessor::observeLinearChanges(std::atomic<uint64_t>* counter) noexcept
{ if (linear) linear->observeChanges(counter); }
juce::String ParametricEqProcessor::linearError() const
{
    if (!linear) return {};
    const auto error = linear->error();
    return juce::String::fromUTF8(error.c_str()); // Pending is separate from a failed design.
}
ParametricEqProcessor::Settings ParametricEqProcessor::linearAudibleSettings() const
{ return linear ? linear->audibleSettings() : settings(); }
bool ParametricEqProcessor::restoreLinearAudibleTuning()
{
    if (!linear || !isPrepared() || linearEditPending() || linear->error().empty()) return false;
    const auto applied = linear->audibleSettings();
    if (!valid(applied) || applied == settings()) return false;

    Tuning values{};
    values[0] = applied.preampDb;
    for (size_t band = 0; band < applied.bands.size(); ++band)
    {
        values[1 + band * 2] = applied.bands[band].frequencyHz;
        values[2 + band * 2] = applied.bands[band].gainDb;
        if (band > 0 && band < 4) values[10 + band] = applied.bands[band].q;
    }
    applyTuningValues(values);
    return true;
}
size_t ParametricEqProcessor::linearTapCount() const noexcept { return linear ? linear->tapCount() : 0; }
size_t ParametricEqProcessor::linearGroupDelaySamples() const noexcept { return linear ? linear->groupDelaySamples() : 0; }
size_t ParametricEqProcessor::preparedInputHistorySamples() const noexcept { return linear ? linear->inputHistorySamples() : 0; }
double ParametricEqProcessor::linearMaximumErrorDb() const noexcept { return linear ? linear->measuredErrorDb() : 0; }
std::vector<float> ParametricEqProcessor::linearPreparedImpulse() const { return linear ? linear->impulse() : std::vector<float>{}; }
} // namespace aura
