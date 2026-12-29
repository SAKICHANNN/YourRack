#include "IntuitiveProcessor.h"
#include "TuningComparisonState.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
namespace
{
// One owner writes the panel. All JUCE AudioParameterFloat accesses and
// these sequence operations are sequentially consistent. A DSP block that
// overlaps a recall keeps its previous targets without spinning or retrying.
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
struct PanelWrite final
{
    explicit PanelWrite(std::atomic<std::uint32_t>& value) : sequence(value) { ++sequence; }
    ~PanelWrite() { ++sequence; }
    PanelWrite(const PanelWrite&) = delete;
    std::atomic<std::uint32_t>& sequence;
};
// Constructed outside the audio callback; no temporary JUCE String allocation
// is needed when deriving the private child's four control targets.
const std::array<juce::String, 4> colourIds{"drive", "bias", "mix", "trim"};
bool finiteFloat(float value) noexcept
{
    return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
}
bool neutral(const IntuitiveKernel::Settings &s) noexcept
{
    return std::all_of(s.begin(),s.end(),[](float value) { return value == 0; });
}
} // namespace

IntuitiveProcessor::IntuitiveProcessor()
{
    const auto &descriptors = IntuitiveKernel::descriptors();
    for (std::size_t n = 0; n < controls.size(); ++n)
        addParameter(controls[n] = new juce::AudioParameterFloat(descriptors[n].id,
            juce::String::fromUTF8(descriptors[n].en),juce::NormalisableRange<float>(-1.f,1.f,.001f),0.f));
    setLatencySamples(0);
}
IntuitiveProcessor::Settings IntuitiveProcessor::rawSettings() const noexcept
{
    Settings raw{};
    for (std::size_t n = 0; n < raw.size(); ++n) raw[n] = controls[n]->get();
    return raw;
}
IntuitiveProcessor::Settings IntuitiveProcessor::settings() const noexcept
{
    const auto raw = rawSettings();
    return IntuitiveKernel::validSettings(raw) ? IntuitiveKernel::canonical(raw) : raw;
}
bool IntuitiveProcessor::readAudioTargets(Settings& raw) const noexcept
{
    const auto sequence = recallSequence.load();
    if (sequence & 1u) return false;
    raw = rawSettings();
    return sequence == recallSequence.load();
}
bool IntuitiveProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!finiteFloat(value) || value < -1 || value > 1) return false;
    const auto &descriptors = IntuitiveKernel::descriptors();
    for (std::size_t n = 0; n < controls.size(); ++n)
        if (id == descriptors[n].id) { *controls[n] = value; return true; }
    return false;
}
void IntuitiveProcessor::initialiseVoicingComparison()
{
    if (voicingBanksInitialised) return;
    voicingBanks[0] = voicingBanks[1] = settings();
    voicingBank = 0; voicingBanksInitialised = true;
}
int IntuitiveProcessor::voicingComparisonSelection()
{
    initialiseVoicingComparison(); return voicingBank;
}
std::array<IntuitiveProcessor::Settings, 2> IntuitiveProcessor::voicingComparisonTargets() const noexcept
{
    const auto current = settings();
    if (!voicingBanksInitialised) return {current, current};
    auto targets = voicingBanks;
    targets[std::size_t(voicingBank)] = current;
    return targets;
}
bool IntuitiveProcessor::selectVoicingComparison(int bank)
{
    if (bank < 0 || bank > 1 || (recallSequence.load() & 1u)) return false;
    initialiseVoicingComparison();
    if (bank == voicingBank) return true;
    if (!IntuitiveKernel::validSettings(voicingBanks[size_t(bank)])) return false;
    voicingBanks[size_t(voicingBank)] = settings();
    voicingBank = bank;
    return recallVoicing(voicingBanks[size_t(bank)]);
}
bool IntuitiveProcessor::recallVoicing(const Settings& target)
{
    if ((recallSequence.load() & 1u) || !IntuitiveKernel::validSettings(target)) return false;
    const PanelWrite write(recallSequence);
    ++voicingRevision;
    for (size_t n = 0; n < controls.size(); ++n)
    {
        auto* parameter = controls[n];
        parameter->beginChangeGesture();
        parameter->setValueNotifyingHost(parameter->convertTo0to1(target[n]));
        parameter->endChangeGesture();
    }
    return true;
}
std::optional<IntuitiveProcessor::VoicingCopyUndo> IntuitiveProcessor::copyVoicingComparison()
{
    initialiseVoicingComparison();
    const auto current = settings();
    if (!IntuitiveKernel::validSettings(current)) return std::nullopt;
    voicingBanks[size_t(voicingBank)] = current;
    auto &other = voicingBanks[size_t(1 - voicingBank)];
    if (other == current) return std::nullopt;
    const VoicingCopyUndo undo{this, ++voicingRevision, other};
    other = current;
    return undo;
}
bool IntuitiveProcessor::canUndoVoicingCopy(const VoicingCopyUndo &undo) const noexcept
{
    return undo.owner == this && voicingBanksInitialised && undo.revision != 0 && undo.revision == voicingRevision;
}
bool IntuitiveProcessor::undoVoicingCopy(const VoicingCopyUndo &undo) noexcept
{
    if (!canUndoVoicingCopy(undo) || !IntuitiveKernel::validSettings(undo.previous)) return false;
    voicingBanks[size_t(1 - voicingBank)] = undo.previous;
    ++voicingRevision;
    return true;
}
bool IntuitiveProcessor::updateColour(const Settings &s) noexcept
{
    const auto next = IntuitiveKernel::colourTargets(s);
    if (!std::all_of(next.begin(),next.end(),[](float value) { return finiteFloat(value); })) return false;
    if (colourTargetKnown && next == colourTarget) return true;
    for (std::size_t n = 0; n < next.size(); ++n)
        if ((!colourTargetKnown || colourTarget[n] != next[n]) && !colour.setParameterPlain(colourIds[n],next[n])) return false;
    colourTarget = next;
    colourTargetKnown = true;
    colourWasActive |= next[2] != 0;
    return true;
}
void IntuitiveProcessor::prepareToPlay(double sampleRate, int frames)
{
    releaseResources();
    const auto targets = settings();
    if (frames < 1 || frames > maxFrames || !IntuitiveKernel::validRate(sampleRate)
        || !IntuitiveKernel::validSettings(targets) || !updateColour(targets)) return;
    colour.prepareToPlay(sampleRate,frames);
    const int latency = colour.getLatencySamples();
    if (!colour.isPrepared() || latency <= 0 || latency > maxFrames || !kernel.prepare(targets,sampleRate))
    { releaseResources(); return; }
    try
    {
        for (auto &channel : dryDelay) channel.assign(std::size_t(latency),0.f);
    }
    catch (...) { releaseResources(); return; }
    dryPosition = 0;
    neutralTarget = neutral(targets); neutralRemaining = 0;
    setLatencySamples(latency);
    failed.store(false,std::memory_order_release);
    publishedRate.store(sampleRate,std::memory_order_release);
}
void IntuitiveProcessor::releaseResources()
{
    publishedRate.store(0,std::memory_order_release);
    kernel.release(); colour.releaseResources();
    for (auto &channel : dryDelay) channel.clear();
    dryPosition = 0; colourInputHighWater = 0;
    colourTarget = {}; colourTargetKnown = colourWasActive = false;
    appliedRawTargets.reset();
    neutralTarget = true; neutralRemaining = 0;
    setLatencySamples(0);
    // A prior processing failure survives release and failed preparation.
}
void IntuitiveProcessor::reset()
{
    appliedRawTargets.reset();
    Settings raw{};
    const bool current = readAudioTargets(raw) && IntuitiveKernel::validSettings(raw);
    if (kernel.isPrepared() && current)
    {
        const auto target = IntuitiveKernel::canonical(raw);
        // An edit can arrive just before reset, before processBlock has copied
        // its colour targets. Reset both stages to the same current settings.
        if (!updateColour(target) || !kernel.setSettings(target))
            failed.store(true,std::memory_order_release);
        neutralTarget = neutral(target);
    }
    kernel.reset();
    // The child clears its prepared FIR, dry delay and DC histories without
    // allocating or re-preparing, while retaining its targets and latency.
    colour.reset();
    for (auto &channel : dryDelay) std::fill(channel.begin(),channel.end(),0.f);
    dryPosition = 0;
    neutralRemaining = 0;
    // At neutral the exact reset dry delay masks that child's hidden history.
    // Reset and state restore intentionally do not heal a sticky failure.
}
void IntuitiveProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &midi)
{
    juce::ScopedNoDenormals noDenormals;
    auto fail = [&]
    {
        buffer.clear(); failed.store(true,std::memory_order_release);
    };
    if (processingFailed() || !isPrepared() || !colour.isPrepared() || !kernel.isPrepared()
        || buffer.getNumChannels() != 2 || buffer.getNumSamples() > maxFrames
        || dryDelay[0].empty() || dryDelay[1].size() != dryDelay[0].size()) { fail(); return; }
    Settings raw{};
    const bool targetsChanged = readAudioTargets(raw) && (!appliedRawTargets || raw != *appliedRawTargets);
    if (targetsChanged && !IntuitiveKernel::validSettings(raw)) { fail(); return; }
    const int frames = buffer.getNumSamples();
    // The child sanitizes nonfinite samples. Check original PCM first so that
    // containment cannot become an apparently healthy block at our boundary.
    double peak = 0;
    for (int channel = 0; channel < 2; ++channel)
        for (int n = 0; n < frames; ++n)
        {
            const float value = buffer.getSample(channel,n);
            if (!finiteFloat(value)) { fail(); return; }
            peak = std::max(peak,std::abs(double(value)));
        }
    if (targetsChanged)
    {
        const auto target = IntuitiveKernel::canonical(raw);
        if (!updateColour(target) || !kernel.setSettings(target)) { fail(); return; }
        appliedRawTargets = raw;
        const bool nowNeutral = neutral(target);
        if (nowNeutral && !neutralTarget) neutralRemaining = std::max(1,int(std::round(preparedSampleRate()*.02)));
        else if (!nowNeutral) neutralRemaining = 0;
        neutralTarget = nowNeutral;
    }
    colourInputHighWater = std::max(colourInputHighWater,peak);
    // ColorProcessor exposes no sticky float-overflow observation. Its bounded
    // residual topology is intended for audio-scale inputs. Once colour has
    // been active, conservatively reject extraordinary finite magnitudes with
    // 4096x float headroom, including retained histories. This is an explicit
    // containment bound, not an observed child error or a limiter. Ordinary
    // float audio above 1 remains supported. Pure neutral preserves all finite
    // input bits through the fixed dry delay, even near the float maximum.
    if (colourWasActive && colourInputHighWater > double(std::numeric_limits<float>::max())/4096.)
    { fail(); return; }
    if (!frames) return;
    for (int n = 0; n < frames; ++n)
    {
        for (std::size_t channel = 0; channel < 2; ++channel)
        {
            neutralScratch[channel][std::size_t(n)] = dryDelay[channel][dryPosition];
            dryDelay[channel][dryPosition] = buffer.getSample(int(channel),n);
        }
        if (++dryPosition == dryDelay[0].size()) dryPosition = 0;
    }
    colour.processBlock(buffer,midi);
    if (!kernel.process(buffer.getWritePointer(0),buffer.getWritePointer(1),std::size_t(frames)))
    { fail(); return; }
    if (neutralTarget)
        for (int n = 0; n < frames; ++n)
        {
            if (neutralRemaining > 0) --neutralRemaining;
            if (neutralRemaining == 0)
                for (int channel = 0; channel < 2; ++channel)
                    buffer.setSample(channel,n,neutralScratch[std::size_t(channel)][std::size_t(n)]);
        }
}
double IntuitiveProcessor::getTailLengthSeconds() const
{
    // Conventional decay allowance, not mathematically finite support. Fixed
    // IIR filters, envelope followers, the original colour DC filter and the
    // <=.55 feedback network retain recursive histories. Graph history must
    // remain UNKNOWN. All-neutral output is only the declared fixed dry delay.
    return isPrepared() ? 2. + colour.getTailLengthSeconds() : 0.;
}
void IntuitiveProcessor::getStateInformation(juce::MemoryBlock &destination)
{
    stateSaved = false; destination.reset();
    const auto current = settings();
    std::array<std::uint8_t,IntuitiveKernel::stateSize> bytes{};
    if (!IntuitiveKernel::encodeState(current,bytes)) return;
    if (!voicingBanksInitialised || (voicingBank == 0 && voicingBanks[1] == current))
        destination.replaceAll(bytes.data(),bytes.size());
    else
    {
        auto targets = voicingBanks; targets[size_t(voicingBank)] = current;
        comparison_state::Banks<IntuitiveKernel::stateSize> payloads{};
        for (size_t n = 0; n < targets.size(); ++n)
            if (!IntuitiveKernel::encodeState(targets[n],payloads[n])) return;
        const auto comparison = comparison_state::encode<IntuitiveKernel::stateSize>("IVB1",voicingBank,payloads);
        destination.replaceAll(comparison.data(),comparison.size());
    }
    stateSaved = true;
}
void IntuitiveProcessor::setStateInformation(const void *data, int size)
{
    stateAccepted = false;
    std::array<Settings,2> candidates{}; int selected = 0;
    if (size == int(IntuitiveKernel::stateSize))
    {
        if (!IntuitiveKernel::decodeState(data,std::size_t(size),candidates[0])) return;
        candidates[1] = candidates[0];
    }
    else
    {
        comparison_state::Banks<IntuitiveKernel::stateSize> payloads{};
        if (!comparison_state::decode<IntuitiveKernel::stateSize>(data,std::size_t(size),"IVB1",payloads,selected)) return;
        for (size_t n = 0; n < candidates.size(); ++n)
            if (!IntuitiveKernel::decodeState(payloads[n].data(),payloads[n].size(),candidates[n])) return;
    }
    // Nothing changes until both complete target banks have been validated.
    if (recallSequence.load() & 1u) return;
    const PanelWrite write(recallSequence);
    ++voicingRevision;
    for (std::size_t n = 0; n < candidates[size_t(selected)].size(); ++n) *controls[n] = candidates[size_t(selected)][n];
    voicingBanks = candidates; voicingBank = selected; voicingBanksInitialised = true;
    stateAccepted = true;
    // Only targets change. The next audio block applies the existing ramps;
    // no kernel/colour preparation, reset, delay clearing or fault healing.
}
} // namespace aura
