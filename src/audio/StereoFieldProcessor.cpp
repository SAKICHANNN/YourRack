#include "StereoFieldProcessor.h"
namespace aura {
static_assert(std::atomic<double>::is_always_lock_free);
StereoFieldProcessor::StereoFieldProcessor(){
 addParameter(width=new juce::AudioParameterFloat("widthPercent","Width (%)",juce::NormalisableRange<float>(0,200,.1f),100));
 addParameter(gain=new juce::AudioParameterFloat("gainDb","Output trim (dB)",juce::NormalisableRange<float>(-12,0,.01f),0));
 addParameter(swapChannels=new juce::AudioParameterBool("swapChannels","Swap left/right",false));
}
StereoFieldSettings StereoFieldProcessor::settings() const noexcept{return {width->get(),gain->get(),swapChannels->get()};}
bool StereoFieldProcessor::setParameterPlain(const juce::String& id,float v){
 if(!std::isfinite(v))return false;
 if(id=="widthPercent"&&v>=0&&v<=200){*width=v;return true;}
 if(id=="gainDb"&&v>=-12&&v<=0){*gain=v;return true;}
 if(id=="swapChannels"&&(v==0||v==1)){*swapChannels=v==1;return true;}
 return false;
}
void StereoFieldProcessor::prepareToPlay(double rate,int frames){releaseResources();if(frames>0&&kernel.prepare(settings(),rate)&&outputObservation.prepare(rate))preparedRate.store(rate,std::memory_order_release);}
void StereoFieldProcessor::releaseResources(){preparedRate.store(0,std::memory_order_release);kernel.release();outputObservation.release();}
void StereoFieldProcessor::reset(){if(kernel.isPrepared())kernel.setSettings(settings());kernel.reset();outputObservation.reset();}
void StereoFieldProcessor::processBlock(juce::AudioBuffer<float>& audio,juce::MidiBuffer&){
 juce::ScopedNoDenormals noDenormals;
 if(audio.getNumChannels()!=2||!kernel.setSettings(settings())){audio.clear();return;}
 kernel.process(audio.getWritePointer(0),audio.getWritePointer(1),size_t(audio.getNumSamples()));
 outputObservation.process(audio.getReadPointer(0),audio.getReadPointer(1),size_t(audio.getNumSamples()));
}
void StereoFieldProcessor::getStateInformation(juce::MemoryBlock& b)
{
 b.reset();
 saved=false;
 const auto s=settings();
 std::array<uint8_t,StereoFieldKernel::stateSize> state{};
 if(!StereoFieldKernel::encode({s.widthPercent,s.gainDb},state))return;
 b.replaceAll(state.data(),state.size());
 // Keep legacy unswapped sessions byte-identical. The APO profile remains 12 bytes.
 constexpr uint8_t swapped=1;
 if(s.swapChannels)b.append(&swapped,sizeof(swapped));
 saved=true;
}
void StereoFieldProcessor::setStateInformation(const void* data,int size)
{
 accepted=false;
 constexpr int profileSize=int(StereoFieldKernel::stateSize);
 if(!data||(size!=profileSize&&size!=profileSize+1))return;
 const bool swapped=size==profileSize+1;
 if(swapped&&static_cast<const uint8_t*>(data)[profileSize]!=1)return;
 StereoFieldSettings s;
 if(!StereoFieldKernel::decode(data,profileSize,s))return;
 *width=s.widthPercent;
 *gain=s.gainDb;
 *swapChannels=swapped;
 accepted=true;
}
}
