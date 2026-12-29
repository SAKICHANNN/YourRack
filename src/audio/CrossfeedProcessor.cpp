#include "CrossfeedProcessor.h"
#include <limits>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<float>::is_always_lock_free);
namespace
{
constexpr std::array<const char *, 4> ids{"feed", "cutoffHz", "delayMs", "trimDb"};
constexpr std::array<const char *, 4> names{"Crossfeed (%)", "Cutoff (Hz)", "Cross-path delay (ms)", "Output trim (dB)"};
constexpr std::array<float, 4> lower{0, 200, 0, -12}, upper{40, 2000, 1, 0};
constexpr std::array<float, 4> defaults{0, 700, .35f, 0}, intervals{.01f, 1, .001f, .01f};
}
CrossfeedProcessor::CrossfeedProcessor()
{
    for (std::size_t n = 0; n < controls.size(); ++n)
    {
        juce::NormalisableRange<float> range(lower[n], upper[n], intervals[n]);
        if (n == 1) range.setSkewForCentre(700);
        addParameter(controls[n] = new juce::AudioParameterFloat(ids[n], names[n], range, defaults[n]));
    }
    setLatencySamples(0);
}
CrossfeedProcessor::Settings CrossfeedProcessor::settings() const noexcept
{
    const Settings raw{controls[0]->get(), controls[1]->get(), controls[2]->get(), controls[3]->get()};
    // JUCE snaps by multiplying a binary32 interval (e.g. .001f * 357),
    // whereas XFD1 uses a canonical decimal division (357 / 1000). Those
    // representations can differ by one ULP. Expose and process the same
    // canonical target that capture/portable restore use, after validating
    // the raw controls so snapping never heals an invalid parameter.
    return CrossfeedKernel::validSettings(raw) ? CrossfeedKernel::canonical(raw) : raw;
}
bool CrossfeedProcessor::setParameterPlain(const juce::String &id, float value)
{
    if (!std::isfinite(value)) return false;
    for (std::size_t n = 0; n < controls.size(); ++n)
        if (id == ids[n])
        {
            if (value < lower[n] || value > upper[n]) return false;
            *controls[n] = value;
            return true;
        }
    return false;
}
void CrossfeedProcessor::prepareToPlay(double rate, int frames)
{
    releaseResources();
    if (frames > 0 && kernel.prepare(settings(), rate)) publishedRate.store(rate, std::memory_order_release);
}
void CrossfeedProcessor::releaseResources()
{
    publishedRate.store(0, std::memory_order_release);
    kernel.release();
    setLatencySamples(0);
}
void CrossfeedProcessor::reset()
{
    if (kernel.isPrepared()) kernel.setSettings(settings());
    kernel.reset();
}
void CrossfeedProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &)
{
    juce::ScopedNoDenormals noDenormals;
    if (!kernel.isPrepared() || buffer.getNumChannels() != 2 || !kernel.setSettings(settings()))
    { buffer.clear(); return; }
    kernel.process(buffer.getWritePointer(0), buffer.getWritePointer(1), std::size_t(buffer.getNumSamples()));
}
double CrossfeedProcessor::getTailLengthSeconds() const
{
    // The cross-path IIR does not have strictly finite support, including when
    // hidden by zero feed; histories still advance for later parameter changes.
    return std::numeric_limits<double>::infinity();
}
void CrossfeedProcessor::getStateInformation(juce::MemoryBlock &destination)
{
    stateSaved = false; destination.reset();
    std::array<std::uint8_t, CrossfeedKernel::stateSize> bytes{};
    if (!CrossfeedKernel::encodeState(settings(), bytes)) return;
    destination.replaceAll(bytes.data(), bytes.size());
    stateSaved = true;
}
void CrossfeedProcessor::setStateInformation(const void *data, int size)
{
    stateAccepted = false;
    if (size != int(CrossfeedKernel::stateSize)) return;
    Settings candidate;
    if (!CrossfeedKernel::decodeState(data, std::size_t(size), candidate)) return;
    const std::array<float, 4> fields{candidate.feed, candidate.cutoffHz, candidate.delayMs, candidate.trimDb};
    for (std::size_t n = 0; n < controls.size(); ++n) *controls[n] = fields[n];
    stateAccepted = true;
}
} // namespace aura
