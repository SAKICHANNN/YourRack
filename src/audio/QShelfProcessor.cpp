#include "QShelfProcessor.h"
#include <cmath>

namespace aura
{
static_assert(std::atomic<double>::is_always_lock_free);
QShelfProcessor::QShelfProcessor(bool high, Phase mode):highShelf(high), phase(mode)
{
    if (phase != Phase::minimum) linear = std::make_unique<LinearParametricEq>();
    juce::NormalisableRange<float> frequency(20,20000,1); frequency.setSkewForCentre(1000);
    addParameter(hz=new juce::AudioParameterFloat("frequencyHz","Frequency (Hz)",frequency,high?8000.f:80.f));
    addParameter(gain=new juce::AudioParameterFloat("gainDb","Shelf gain (dB)",juce::NormalisableRange<float>(-12,12,.01f),0));
    addParameter(quality=new juce::AudioParameterFloat("shelfQ","Shelf Q",juce::NormalisableRange<float>(.3f,8,.001f),.707f));
}
const juce::String QShelfProcessor::getName() const
{
    return juce::String(highShelf ? "High Q Shelf" : "Low Q Shelf")
        + (phase == Phase::shortLinear ? " (Short Linear Phase)" : phase == Phase::linear ? " (Linear Phase)" : "");
}
QShelfSettings QShelfProcessor::settings() const noexcept { return {highShelf,hz->get(),gain->get(),quality->get()}; }
EqSettings QShelfProcessor::linearSettings() const noexcept
{
    const auto value = settings();
    EqSettings target;
    target.bands[highShelf ? 4 : 0] = {highShelf ? EqBandType::highShelf : EqBandType::lowShelf,
                                     value.frequencyHz, value.gainDb, value.q};
    return target;
}
bool QShelfProcessor::setParameterPlain(const juce::String& id,float value)
{
    if(!std::isfinite(value))return false;
    if(id=="frequencyHz" && value>=20 && value<=20000){*hz=value;return true;}
    if(id=="gainDb" && value>=-12 && value<=12){*gain=value;return true;}
    if(id=="shelfQ" && value>=.3f && value<=8){*quality=value;return true;}
    return false;
}
void QShelfProcessor::prepareToPlay(double rate,int frames)
{
    releaseResources();
    if (frames <= 0) return;
    if (linear)
    {
        const auto read = [](const void* owner, EqSettings& value) noexcept
        {
            const auto& processor = *static_cast<const QShelfProcessor*>(owner);
            const auto before = processor.linearRestoreRevision.load(std::memory_order_acquire);
            if (before & 1) return false;
            value = processor.linearSettings();
            return before == processor.linearRestoreRevision.load(std::memory_order_acquire);
        };
        if (!linear->prepare(linearSettings(), rate, this, read, phase == Phase::shortLinear, true)) return;
        setLatencySamples(int(linear->latencySamples()));
    }
    else if (!kernel.prepare(settings(),rate)) return;
    preparedRate.store(rate,std::memory_order_release);
}
void QShelfProcessor::releaseResources()
{
    preparedRate.store(0,std::memory_order_release);
    if (linear) linear->release(linearSettings());
    else kernel.release();
    setLatencySamples(0);
}
void QShelfProcessor::reset()
{
    if (linear) { linear->reset(); return; }
    if(kernel.isPrepared())kernel.setSettings(settings());kernel.reset();
}
void QShelfProcessor::processBlock(juce::AudioBuffer<float>& audio,juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    if (linear)
    {
        if (!isPrepared() || audio.getNumChannels() != 2) { audio.clear(); return; }
        linear->process(audio.getWritePointer(0), audio.getWritePointer(1), size_t(audio.getNumSamples()));
        return;
    }
    if(!kernel.isPrepared() || audio.getNumChannels()!=2 || !kernel.setSettings(settings())){audio.clear();return;}
    kernel.process(audio.getWritePointer(0),audio.getWritePointer(1),size_t(audio.getNumSamples()));
}
double QShelfProcessor::getTailLengthSeconds() const
{
    if (!linear) return std::numeric_limits<double>::infinity();
    const auto rate = sampleRate();
    return rate > 0 ? double(preparedInputHistorySamples()) / rate : 0;
}
bool QShelfProcessor::linearEditPending() const noexcept
{ return linear && isPrepared() && linear->pending(linearSettings()); }
bool QShelfProcessor::linearRequestedIsAudible() const noexcept
{
    return !linear || !isPrepared() || (!(linearRestoreRevision.load(std::memory_order_acquire) & 1)
        && linear->requestedIsAudible(linearSettings()));
}
bool QShelfProcessor::canRestoreLinearAudibleTuning() const
{ return linear && isPrepared() && !linearEditPending() && !linearRequestedIsAudible() && !linear->error().empty(); }
bool QShelfProcessor::restoreLinearAudibleTuning()
{
    if (!canRestoreLinearAudibleTuning()) return false;
    const auto applied = linear->audibleSettings().bands[highShelf ? 4 : 0];
    linearRestoreRevision.fetch_add(1, std::memory_order_acq_rel);
    const auto restore = [](juce::AudioParameterFloat& parameter, float target)
    {
        if (parameter.get() == target) return;
        parameter.beginChangeGesture();
        parameter = target;
        parameter.endChangeGesture();
    };
    restore(*hz, applied.frequencyHz);
    restore(*gain, applied.gainDb);
    restore(*quality, applied.q);
    linearRestoreRevision.fetch_add(1, std::memory_order_release);
    return true;
}
std::size_t QShelfProcessor::preparedInputHistorySamples() const noexcept
{ return linear ? linear->inputHistorySamples() : 0; }
juce::String QShelfProcessor::linearError() const
{ return linear ? juce::String(linear->error()) : juce::String(); }
void QShelfProcessor::observeLinearChanges(std::atomic<std::uint64_t>* generation) noexcept
{ if (linear) linear->observeChanges(generation); }
void QShelfProcessor::getStateInformation(juce::MemoryBlock& bytes)
{
    bytes.reset();saved=false;std::array<uint8_t,QShelfKernel::stateSize> state{};
    if (!linearRequestedIsAudible()) return;
    if(!QShelfKernel::encodeState(settings(),state))return;
    bytes.replaceAll(state.data(),state.size());saved=true;
}
void QShelfProcessor::setStateInformation(const void* data,int size)
{
    accepted=false;QShelfSettings next;
    if(size!=int(QShelfKernel::stateSize) || !QShelfKernel::decodeState(data,size_t(size),next) || next.high!=highShelf)return;
    if (linear) linearRestoreRevision.fetch_add(1, std::memory_order_acq_rel);
    *hz=next.frequencyHz;*gain=next.gainDb;*quality=next.q;
    if (linear) linearRestoreRevision.fetch_add(1, std::memory_order_release);
    accepted=true;
}
}
