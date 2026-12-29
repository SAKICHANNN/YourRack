#include "TransparentToneProcessor.h"
#include "ui/TransparentToneEditor.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
namespace
{
constexpr uint32_t magic = 0x31504e54u; // TNP1, then six LE binary32 targets.
uint32_t readLE(const uint8_t* bytes) noexcept
{
    uint32_t value = 0;
    for (int n=0;n<4;++n) value |= uint32_t(bytes[n]) << (8*n);
    return value;
}
void writeLE(uint8_t* bytes, uint32_t value) noexcept
{ for (int n=0;n<4;++n) bytes[n]=uint8_t(value>>(8*n)); }
}
TransparentToneProcessor::TransparentToneProcessor()
{
    const auto& d=TransparentToneKernel::descriptors();
    for(size_t n=0;n<controls.size();++n)
        addParameter(controls[n]=new juce::AudioParameterFloat(d[n].id,
            juce::String::fromUTF8(d[n].en),juce::NormalisableRange<float>(-1,1,.001f),0));
    setLatencySamples(0);
}
juce::AudioProcessorEditor* TransparentToneProcessor::createEditor()
{ return new TransparentToneEditor(*this); }
TransparentToneProcessor::Settings TransparentToneProcessor::settings() const noexcept
{
    Settings values{};
    for(size_t n=0;n<values.size();++n) values[n]=controls[n]->get();
    return TransparentToneKernel::validSettings(values) ? TransparentToneKernel::canonical(values) : values;
}
bool TransparentToneProcessor::setParameterPlain(const juce::String& id,float value)
{
    if(!std::isfinite(value)||value < -1||value > 1 || (publication.load() & 1u)) return false;
    const auto& d=TransparentToneKernel::descriptors();
    for(size_t n=0;n<controls.size();++n) if(id==d[n].id){*controls[n]=value;return true;}
    return false;
}
bool TransparentToneProcessor::publishCurve(const Settings& values, bool gestures)
{
    if (!TransparentToneKernel::validSettings(values)) return false;
    const auto next = TransparentToneKernel::canonical(values);
    auto revision = publication.load();
    if ((revision & 1u) || !publication.compare_exchange_strong(revision, revision + 1u)) return false;
    const juce::ScopeGuard finish{[this] { ++publication; }};
    for (std::size_t i = 0; i < controls.size(); ++i)
    {
        auto& parameter = *controls[i];
        if (!gestures) { parameter = next[i]; continue; }
        if (parameter.get() == next[i]) continue;
        parameter.beginChangeGesture();
        parameter.setValueNotifyingHost(parameter.convertTo0to1(next[i]));
        parameter.endChangeGesture();
    }
    return true;
}
bool TransparentToneProcessor::updateCurve() noexcept
{
    // Keep rendering the last complete curve while the host receives the six
    // notifications. Never spin, allocate or reset IIR history on the audio thread.
    const auto revision = publication.load();
    if (revision & 1u) return true;
    const auto next = settings();
    return revision != publication.load() || kernel.setSettings(next);
}
void TransparentToneProcessor::prepareToPlay(double sr,int frames)
{
    releaseResources();
    if(frames<1||frames>maxFrames||!kernel.prepare(settings(),sr)) return;
    failed.store(false,std::memory_order_release);
    rate.store(sr,std::memory_order_release);
}
void TransparentToneProcessor::releaseResources()
{
    rate.store(0,std::memory_order_release);kernel.release();
    // A failure remains observable until a valid fresh preparation.
}
void TransparentToneProcessor::reset() { kernel.reset(); }
void TransparentToneProcessor::processBlock(juce::AudioBuffer<float>& audio,juce::MidiBuffer&)
{
    juce::ScopedNoDenormals denormals;
    if(processingFailed()||!isPrepared()||audio.getNumChannels()!=2||audio.getNumSamples()>maxFrames
        ||!updateCurve()
        ||!kernel.process(audio.getWritePointer(0),audio.getWritePointer(1),size_t(audio.getNumSamples())))
    {audio.clear();failed.store(true,std::memory_order_release);}
}
void TransparentToneProcessor::getStateInformation(juce::MemoryBlock& output)
{
    output.reset();saved=false;
    const auto revision = publication.load();
    if (revision & 1u) return;
    const auto values=settings();
    if(revision != publication.load() || !TransparentToneKernel::validSettings(values)) return;
    std::array<uint8_t,stateSize> bytes{};writeLE(bytes.data(),magic);
    for(size_t n=0;n<values.size();++n)writeLE(bytes.data()+4+4*n,std::bit_cast<uint32_t>(values[n]));
    output.replaceAll(bytes.data(),bytes.size());saved=true;
}
void TransparentToneProcessor::setStateInformation(const void* data,int size)
{
    accepted=false;
    if(!data||size!=stateSize) return;
    const auto* bytes=static_cast<const uint8_t*>(data);if(readLE(bytes)!=magic)return;
    Settings next{};
    for(size_t n=0;n<next.size();++n)next[n]=std::bit_cast<float>(readLE(bytes+4+4*n));
    accepted=publishCurve(next, false);
}
double TransparentToneProcessor::previewSampleRate() const noexcept
{ const auto sr=preparedSampleRate();return sr>0 ? sr : 48000.; }
double TransparentToneProcessor::targetHeadroomDb() const noexcept
{ return TransparentToneKernel::headroomDb(settings(),previewSampleRate()); }
double TransparentToneProcessor::targetResponseDb(double hz) const noexcept
{
    const auto magnitude=std::abs(TransparentToneKernel::response(settings(),previewSampleRate(),hz));
    return magnitude>0&&std::isfinite(magnitude) ? 20*std::log10(magnitude) : -120.;
}
}
