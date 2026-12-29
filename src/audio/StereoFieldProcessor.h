#pragma once
#include "Processors.h"
#include "StereoFieldKernel.h"
#include "StereoObservation.h"
#include <atomic>
namespace aura {
class StereoFieldProcessor final : public EffectBase {
public:
 StereoFieldProcessor();
 const juce::String getName() const override{return "Stereo Field";}
 StereoFieldSettings settings() const noexcept;
 bool setParameterPlain(const juce::String&,float);
 void prepareToPlay(double,int) override;
 void releaseResources() override;
 void reset() override;
 void processBlock(juce::AudioBuffer<float>&,juce::MidiBuffer&) override;
 void getStateInformation(juce::MemoryBlock&) override;
 void setStateInformation(const void*,int) override;
 bool isPrepared() const noexcept{return preparedRate.load(std::memory_order_acquire)>0;}
 bool stateWasAccepted() const noexcept{return accepted;}
 bool stateSaveSucceeded() const noexcept{return saved;}
 bool readOutputObservation(StereoObservation& value) const noexcept{return outputObservation.read(value);}
private:
 juce::AudioParameterFloat *width=nullptr,*gain=nullptr;
 juce::AudioParameterBool* swapChannels=nullptr;
 StereoFieldKernel kernel;std::atomic<double> preparedRate{0};bool accepted=true,saved=false;
 StereoObservationMeter outputObservation;
};
}
