#include "audio/ProcessGraph.h"
#include "audio/PluginLibrary.h"
#include "audio/StereoFieldProcessor.h"
#include <array>
#include <cmath>
namespace aura {
juce::var runStereoFieldProcessorTests(){
 juce::Array<juce::var> cases;int failed=0;
 auto check=[&](juce::String name,bool ok){auto* r=new juce::DynamicObject();r->setProperty("name",name);r->setProperty("passed",ok);cases.add(juce::var(r));failed+=!ok;};
 PluginLibrary library;
 // Actual adapter/graph PCM, PDC and state now include the two internal 4x rates.
 for(double rate:{44100.,48000.,88200.,96000.,176400.,192000.,352800.,384000.}){
  const auto label=juce::String(rate);ProcessGraph graph;graph.protection=false;
  auto slot=library.builtin("stereo-field");auto* field=slot?dynamic_cast<StereoFieldProcessor*>(slot->processor.get()):nullptr;
  check(label+" registry creates stereo field",field!=nullptr);if(!field)continue;
  field->setParameterPlain("widthPercent",200);field->setParameterPlain("gainDb",-3);graph.master.slots.push_back(std::move(slot));
  juce::String error;const auto before=graph.session(&error);
  check(label+" native provider prepares with zero PDC",error.isEmpty()&&graph.prepare(rate,256).isEmpty()&&field->isPrepared()&&graph.pdcLatency==0);
  std::array<float,256> l{},r{},ol{},orr{};l.fill(.4f);r.fill(-.2f);const float* in[]{l.data(),r.data()};float* out[]{ol.data(),orr.data()};
  graph.process(in,2,out,2,256);bool pcm=true;const double trim=std::pow(10.,-3./20.);
  for(size_t i=0;i<256;++i)pcm&=std::abs(ol[i]-.35*trim)<1e-6&&std::abs(orr[i]+.25*trim)<1e-6;
  check(label+" real master graph implements normalized M/S matrix",pcm);graph.stop();const auto saved=graph.session(&error);
  ProcessGraph reload;check(label+" captured state reopens with exact provider state",error.isEmpty()&&saved["master"]["slots"][0]["state"]==before["master"]["slots"][0]["state"]&&reload.loadSession(saved,library).isEmpty()&&dynamic_cast<StereoFieldProcessor*>(reload.master.slots[0]->processor.get())!=nullptr);
  field->setParameterPlain("swapChannels",1);
  const auto swapped=graph.session(&error);
  ProcessGraph swappedGraph; swappedGraph.protection=false;
  const bool swapReady=error.isEmpty()&&swappedGraph.loadSession(swapped,library).isEmpty()
   &&swappedGraph.prepare(rate,256).isEmpty();
  auto* swappedField=swapReady?dynamic_cast<StereoFieldProcessor*>(swappedGraph.master.slots[0]->processor.get()):nullptr;
  bool swappedPcm=swappedField&&swappedField->settings().swapChannels&&swappedGraph.pdcLatency==0;
  if(swappedPcm){
   swappedGraph.process(in,2,out,2,256);
   for(size_t i=0;i<256;++i)swappedPcm&=std::abs(ol[i]+.25*trim)<1e-6&&std::abs(orr[i]-.35*trim)<1e-6;
  }
  check(label+" saved swap reopens with exchanged widened PCM and zero PDC",swappedPcm);
  auto bad=saved.clone();bad["master"]["slots"][0].getDynamicObject()->setProperty("state",juce::MemoryBlock{}.toBase64Encoding());ProcessGraph missing;
  check(label+" empty state is retained missing rather than silent defaults",missing.loadSession(bad,library).isEmpty()&&!missing.master.slots[0]->processor&&missing.master.slots[0]->error.contains("restore failed")&&missing.session()["master"]["slots"][0]["state"]==bad["master"]["slots"][0]["state"]);
 }
 {
  StereoFieldProcessor field;
  juce::MemoryBlock original, swapped;
  field.getStateInformation(original);
  field.prepareToPlay(48000,1024);
  juce::AudioBuffer<float> audio(2,960);
  juce::MidiBuffer midi;
  const auto transition = [&](bool reverse){
   for(int i=0;i<audio.getNumSamples();++i){audio.setSample(0,i,.5f);audio.setSample(1,i,-.25f);}
   field.processBlock(audio,midi);
   const float first=reverse?-.25f:.5f, last=reverse?.5f:-.25f;
   bool correct=audio.getSample(0,959)==last&&audio.getSample(1,959)==first;
   for(int i=0;i<960;++i){
    const float expected=first+(last-first)*(i+1)/960.f;
    correct&=std::abs(audio.getSample(0,i)-expected)<1e-6f&&std::abs(audio.getSample(1,i)-(.25f-expected))<1e-6f;
   }
   return correct;
  };
  check("live swap is a 20 ms bounded transition",field.setParameterPlain("swapChannels",1)&&transition(false));
  field.getStateInformation(swapped);
  StereoFieldSettings profile;
  const bool hasSwapFlag=swapped.getSize()==StereoFieldKernel::stateSize+1;
  check("APO profile parser refuses a rack swap payload",hasSwapFlag
   &&!StereoFieldKernel::decode(swapped.getData(),swapped.getSize(),profile));
  if(hasSwapFlag){
   static_cast<uint8_t*>(swapped.getData())[StereoFieldKernel::stateSize]=2;
   field.setStateInformation(swapped.getData(),int(swapped.getSize()));
  }
  check("invalid rack suffix leaves the active channel order intact",hasSwapFlag&&!field.stateWasAccepted()&&field.settings().swapChannels);
  field.setStateInformation(original.getData(),int(original.getSize()));
  check("loading a legacy state returns smoothly to normal",field.stateWasAccepted()&&!field.settings().swapChannels&&transition(true));
 }
 for(double rate:{44100.,48000.,88200.,96000.,176400.,192000.,352800.,384000.}){
  const auto label=juce::String(rate);StereoFieldProcessor field;
  field.setParameterPlain("widthPercent",200);field.setParameterPlain("gainDb",-3);
  juce::MemoryBlock before,after;field.getStateInformation(before);field.prepareToPlay(rate,256);
  const int window=int(std::round(rate*.3));juce::MidiBuffer midi;
  int remaining=window;bool pcm=true;
  const double trim=std::pow(10.,-3./20.);
  while(remaining>0){const int size=std::min(remaining,257);juce::AudioBuffer<float> audio(2,size);
   for(int i=0;i<size;++i){audio.setSample(0,i,.4f);audio.setSample(1,i,-.2f);}
   field.processBlock(audio,midi);
   for(int i=0;i<size;++i)pcm&=std::abs(audio.getSample(0,i)-.35*trim)<1e-6&&std::abs(audio.getSample(1,i)+.25*trim)<1e-6;
   remaining-=size;
  }
  StereoObservation observed;check(label+" observation measures actual widened output and preserves zero PDC",field.readOutputObservation(observed)
   &&observed.frames==uint64_t(window)&&observed.validSignal&&observed.validCorrelation
   &&std::abs(observed.correlation+1)<1e-10&&std::abs(observed.leftRms-.35*trim)<1e-6
   &&std::abs(observed.rightRms-.25*trim)<1e-6&&pcm&&field.getLatencySamples()==0);
  field.getStateInformation(after);check(label+" observations never enter STF1 saved state",before==after&&after.getSize()==12);
  const auto publication=observed.publication;
  field.reset();check(label+" reset clears observations with distinct publication",field.readOutputObservation(observed)&&observed.frames==0&&!observed.validSignal&&observed.publication!=publication);
  field.releaseResources();check(label+" release clears observations and preparation",field.readOutputObservation(observed)&&observed.frames==0&&!field.isPrepared());
 }
 auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));return juce::var(result);
}
}
