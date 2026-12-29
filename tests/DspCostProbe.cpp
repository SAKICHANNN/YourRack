#include "audio/FactoryPresets.h"
#include "audio/PluginLibrary.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <numeric>
#include "WorkerPcmReplay.h"
#if defined(_WIN32)
#include <windows.h>
#endif

namespace {
double threadCpuSeconds() {
#if defined(_WIN32)
 FILETIME created{},exited{},kernel{},user{};
 if(!GetThreadTimes(GetCurrentThread(),&created,&exited,&kernel,&user)) return -1;
 auto ticks=[](FILETIME t){return (uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime;};
 return double(ticks(kernel)+ticks(user))*1e-7;
#else
 return -1;
#endif
}
}
// Bounded real-programme comparison through the production graph. This path
// owns files only: no audio-device module, stream, worker or plugin editor.
int programme(const juce::String& sourcePath, const juce::String& destinationPath) {
 const juce::File source(sourcePath), destination(destinationPath);
 if (!juce::File::isAbsolutePath(sourcePath) || !juce::File::isAbsolutePath(destinationPath)
     || !source.existsAsFile() || destination.exists()) return 2;
 juce::WavAudioFormat format;
 auto inputStream=source.createInputStream();
 if(!inputStream) return 3;
 std::unique_ptr<juce::AudioFormatReader> reader(format.createReaderFor(inputStream.release(), true));
 if (!reader || reader->numChannels != 2 || reader->sampleRate != 48000 || reader->lengthInSamples < 1440000) return 3;
 constexpr int count=1440000, blockSize=256;
 juce::AudioBuffer<float> input(2,count);
 if (!reader->read(&input,0,count,0,true,true)) return 4;
 double inputEnergy=0, inputPeak=0;
 for (int c=0;c<2;++c) for(int n=0;n<count;++n) {
  const double x=input.getSample(c,n);
  if (!std::isfinite(x)) return 5;
  inputEnergy+=x*x; inputPeak=(std::max)(inputPeak,std::abs(x));
 }
 if (inputEnergy==0 || destination.createDirectory().failed()) return 6;
 aura::PluginLibrary library;
 juce::Array<juce::var> cases;
 for(const auto* id : {"neutral","gentle-resonance","nearfield-room","colour-space"}) {
  juce::String error;
  const auto scene=aura::makeFactoryPreset(id,error);
  aura::ProcessGraph graph;
  if(error.isNotEmpty() || graph.loadSession(scene,library).isNotEmpty() || graph.prepare(48000,blockSize).isNotEmpty()) return 7;
  if(!destination.getChildFile(juce::String(id)+".aura").replaceWithText(juce::JSON::toString(scene))) return 8;
  // The offline caller now owns active processing, just as the live owner does.
  // The matcher intentionally rejects a merely prepared, stopped graph.
  graph.running.store(true,std::memory_order_release);
  juce::AudioBuffer<float> output(2,count); output.clear();
  std::array<float,blockSize> left{},right{},outLeft{},outRight{};
  const float* ins[]{left.data(),right.data()}; float* outs[]{outLeft.data(),outRight.data()};
  // Flush only enough zero input to retrieve the declared-PDC-aligned excerpt.
  // Longer effect tails are deliberately not included in this 30-second file.
  const int latency=graph.pdcLatency;
  bool matchAttempted=false, matchRequested=false, matchRead=false;
  aura::ProcessGraph::RmsMatch match;
  for(int start=0;start<count+latency;start+=blockSize) {
   // Observe the product's existing matcher once, without applying trims.
   if(!matchAttempted && start>=240000) {
    matchAttempted=true; matchRequested=graph.requestRmsMatch();
   }
   const int frames=(std::min)(blockSize,count+latency-start);
   for(int n=0;n<frames;++n) {
    left[size_t(n)]=start+n<count ? input.getSample(0,start+n) : 0;
    right[size_t(n)]=start+n<count ? input.getSample(1,start+n) : 0;
   }
   graph.process(ins,2,outs,2,frames);
   if(matchRequested && !matchRead && graph.rmsMatchState()==aura::ProcessGraph::RmsMatchState::completed)
    matchRead=graph.readRmsMatch(match);
   if(graph.pluginFailure().isNotEmpty() || graph.needsReprepare()) return 9;
   for(int n=0;n<frames;++n) if(start+n>=latency) {
    output.setSample(0,start+n-latency,outLeft[size_t(n)]);
    output.setSample(1,start+n-latency,outRight[size_t(n)]);
   }
  }
  double energy=0,peak=0,residual=0,maxError=0; int clips=0;
  for(int c=0;c<2;++c) for(int n=0;n<count;++n) {
   const double y=output.getSample(c,n), difference=y-input.getSample(c,n);
   if(!std::isfinite(y)) return 10;
   energy+=y*y; peak=(std::max)(peak,std::abs(y)); residual+=difference*difference;
   maxError=(std::max)(maxError,std::abs(difference)); if(std::abs(y)>=1) ++clips;
  }
  std::unique_ptr<juce::OutputStream> stream=destination.getChildFile(juce::String(id)+".wav").createOutputStream();
  if(!stream) return 11;
  auto writer=format.createWriterFor(stream,juce::AudioFormatWriterOptions{}.withSampleRate(48000)
      .withNumChannels(2).withBitsPerSample(32).withSampleFormat(juce::AudioFormatWriterOptions::SampleFormat::floatingPoint));
  if(!writer || !writer->writeFromAudioSampleBuffer(output,0,count)) return 11;
  writer.reset();
  auto* row=new juce::DynamicObject;
  row->setProperty("preset",id); row->setProperty("declaredPdcFrames",latency);
  row->setProperty("frames",count); row->setProperty("outputRms",std::sqrt(energy/(2*count)));
  row->setProperty("outputPeak",peak); row->setProperty("rmsChangeDb",energy>0 ? juce::var(10*std::log10(energy/inputEnergy)) : juce::var());
  row->setProperty("residualRms",std::sqrt(residual/(2*count))); row->setProperty("maximumAlignedSampleDifference",maxError);
  row->setProperty("numericClipSamples",clips); cases.add(juce::var(row)); graph.stop();
  row->setProperty("rmsMatchRequested",matchRequested); row->setProperty("rmsMatchRead",matchRead);
  if(matchRead) {
   auto* measured=new juce::DynamicObject;
   measured->setProperty("issue",int(match.issue)); measured->setProperty("referenceRms",match.referenceRms);
   measured->setProperty("wetRms",match.wetRms); measured->setProperty("differenceDb",match.differenceDb);
   measured->setProperty("referenceTrimDb",match.referenceTrimDb); measured->setProperty("wetTrimDb",match.wetTrimDb);
   measured->setProperty("completedFrame",juce::int64(match.completedFrame));
   measured->setProperty("measuredFrames",juce::int64(match.measuredFrames));
   measured->setProperty("settleFrames",juce::int64(match.settleFrames));
   measured->setProperty("trimsApplied",false); row->setProperty("rmsMatch",juce::var(measured));
  }
 }
 auto* report=new juce::DynamicObject;
 report->setProperty("source",source.getFullPathName()); report->setProperty("sourceStartFrame",0);
 report->setProperty("frames",count); report->setProperty("sampleRate",48000); report->setProperty("blockFrames",blockSize);
 report->setProperty("inputRms",std::sqrt(inputEnergy/(2*count))); report->setProperty("inputPeak",inputPeak);
 report->setProperty("cases",cases); report->setProperty("audioDevicesOpened",false);
 report->setProperty("scope","Cold-start first30s stereo programme; exact factory states and production graph. Declared PDC removed from output file; longer tails truncated. Float32 WAV, no normalization. RMS/residual are whole-excerpt digital observations, not perceptual quality, resonance truth, calibrated latency, physical DAC, scheduling or sustained qualification.");
 return destination.getChildFile("report.json").replaceWithText(juce::JSON::toString(juce::var(report))) ? 0 : 12;
}
int main(int argc,char** argv) {
 juce::ScopedJuceInitialiser_GUI runtime;
 if(argc==4 && juce::String(argv[1])=="--replay-worker") return replayWorkerPcm(juce::String::fromUTF8(argv[2]),juce::String::fromUTF8(argv[3]));
 if(argc==4 && juce::String(argv[1])=="--programme") return programme(juce::String::fromUTF8(argv[2]),juce::String::fromUTF8(argv[3]));
 if(argc!=1) return 2;
 aura::PluginLibrary library;
 auto* report=new juce::DynamicObject;
 juce::Array<juce::var> cases;
 bool healthy=true;
 constexpr int warmup=256,blocks=4096,frames=256;
 constexpr double rate=48000;
 for(int removed=-1;removed<4;++removed) {
  juce::String error;
  aura::ProcessGraph graph;
  auto scene=aura::makeFactoryPreset("colour-space",error);
  if(error.isNotEmpty() || graph.loadSession(scene,library).isNotEmpty()) return 2;
  if(removed>=0 && removed<3) graph.lanes[0]->slots.erase(graph.lanes[0]->slots.begin()+removed);
  if(removed==3) graph.master.slots.clear();
  if(graph.prepare(rate,frames).isNotEmpty())return 3;
  std::array<float,frames> left{},right{},outLeft{},outRight{};
  const float* input[]{left.data(),right.data()};float* output[]{outLeft.data(),outRight.data()};
  std::vector<double> elapsed;elapsed.reserve(blocks);
  double energy=0,beginCpu=0,endCpu=0;
  for(int b=0;b<warmup+blocks;++b) {
   for(int n=0;n<frames;++n) {
    double p=2*juce::MathConstants<double>::pi*(b*frames+n)/rate;
    left[size_t(n)]=float(.005*(std::sin(83*p)+std::sin(997*p)+std::sin(3103*p)));
    right[size_t(n)]=float(.005*(std::sin(83*p+.3)+std::sin(997*p-.2)+std::sin(3103*p+.1)));
   }
   if(b==warmup)beginCpu=threadCpuSeconds();
   auto start=std::chrono::steady_clock::now();
   graph.process(input,2,output,2,frames);
   auto end=std::chrono::steady_clock::now();
   if(b>=warmup)elapsed.push_back(std::chrono::duration<double,std::micro>(end-start).count());
   for(int n=0;n<frames;++n) {
    healthy &= std::isfinite(outLeft[size_t(n)]) && std::isfinite(outRight[size_t(n)]);
    energy+=double(outLeft[size_t(n)])*outLeft[size_t(n)]+double(outRight[size_t(n)])*outRight[size_t(n)];
   }
  }
  endCpu=threadCpuSeconds();
  healthy &= energy > 1e-8 && graph.pluginFailure().isEmpty() && !graph.needsReprepare();
  std::sort(elapsed.begin(),elapsed.end());
  auto* item=new juce::DynamicObject;
  item->setProperty("removedStage",removed);
  item->setProperty("blocks",blocks);item->setProperty("frames",frames);
  item->setProperty("medianUs",elapsed[elapsed.size()/2]);item->setProperty("p99Us",elapsed[size_t(.99*(elapsed.size()-1))]);
  item->setProperty("maximumUs",elapsed.back());
  item->setProperty("meanUs",std::accumulate(elapsed.begin(),elapsed.end(),0.)/blocks);
  item->setProperty("threadCpuSeconds",beginCpu>=0 && endCpu>=0 ? endCpu-beginCpu : -1.);
  item->setProperty("energy",energy);item->setProperty("latencyFrames",graph.pdcLatency);
  cases.add(juce::var(item));graph.release();
 }
 report->setProperty("healthy",healthy);report->setProperty("sampleRate",rate);
 report->setProperty("blockBudgetUs",frames/rate*1e6);report->setProperty("warmupBlocks",warmup);
 report->setProperty("stageOrder","Color4x, Spectral Resonance, Matrix IR, MASTER Limiter; -1 full chain");
 report->setProperty("cases",juce::var(cases));
 report->setProperty("claimLimit","Offline continuous production graph calls; thread CPU includes source generation and output checking. Wall time includes OS preemption; no worker wakeup, hardware deadline or sustained listening proof.");
 std::cout<<juce::JSON::toString(juce::var(report))<<std::endl;
 return healthy?0:4;
}
