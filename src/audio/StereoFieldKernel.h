#pragma once
#include "SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
namespace aura {
struct StereoFieldSettings { float widthPercent=100, gainDb=0; bool swapChannels=false; };
// Portable normalized M/S matrix. 0%=mono average, 100%=direct, 200%=2x S/M.
// Width above unity attenuates by 1/width, so matrix row absolute sums <=1.
// This bounds this instance relative to finite input peaks, not DAC/chain peaks.
// One stopped owner prepares/resets/state; one audio owner sets/processes.
class StereoFieldKernel {
public:
 static_assert(sizeof(float)==4 && std::numeric_limits<float>::is_iec559);
 static constexpr size_t stateSize=12;
 static double linearTrim(float gainDb) noexcept { return std::pow(10.,double(gainDb)/20.); }
 static bool valid(const StereoFieldSettings& s) noexcept {
  return std::isfinite(s.widthPercent)&&s.widthPercent>=0&&s.widthPercent<=200
   &&std::isfinite(s.gainDb)&&s.gainDb>=-12&&s.gainDb<=0;
 }
 static bool encode(const StereoFieldSettings& s,std::array<uint8_t,stateSize>& b) noexcept {
  if(!valid(s)||s.swapChannels)return false; // STF1 is the width/trim APO profile.
  write(b.data(),0x31465453u);write(b.data()+4,std::bit_cast<uint32_t>(s.widthPercent));write(b.data()+8,std::bit_cast<uint32_t>(s.gainDb));return true;
 }
 static bool decode(const void* data,size_t size,StereoFieldSettings& s) noexcept {
  if(!data||size!=stateSize)return false;const auto* b=static_cast<const uint8_t*>(data);
  if(read(b)!=0x31465453u)return false;
  StereoFieldSettings candidate{std::bit_cast<float>(read(b+4)),std::bit_cast<float>(read(b+8))};
  if(!valid(candidate))return false;s=candidate;return true;
 }
 bool prepare(StereoFieldSettings s,double sampleRate) noexcept {
  release();if(!valid(s)||!supportedInternalProcessingSampleRate(sampleRate))return false;
  ramp=std::max(1,int(std::round(sampleRate*.02)));target=s;ready=true;reset();return true;
 }
 void release() noexcept {ready=false;remaining=0;}
 bool isPrepared() const noexcept{return ready;}
 void reset() noexcept {if(ready){current=coefficients(target);destination=current;remaining=0;}}
 bool setSettings(StereoFieldSettings s) noexcept {
  if(!ready||!valid(s))return false;
  if(s.widthPercent==target.widthPercent&&s.gainDb==target.gainDb&&s.swapChannels==target.swapChannels)return true;
  target=s;destination=coefficients(s);
  if(current==destination){remaining=0;return true;}
  remaining=ramp;
  for(size_t i=0;i<3;++i)step[i]=(destination[i]-current[i])/ramp;
  return true;
 }
 void process(float* left,float* right,size_t frames) noexcept {
  for(size_t i=0;i<frames;++i){
   if(remaining){for(size_t n=0;n<3;++n)current[n]+=step[n];if(!--remaining)current=destination;}
   const double l=left[i],r=right[i];
   if(!ready||!std::isfinite(l)||!std::isfinite(r)){left[i]=right[i]=0;continue;}
   if(current[0]==1&&current[1]==0&&current[2]==1)continue; // Exact neutral float bits, including signed zero.
   if(current[0]==0&&current[1]==1&&current[2]==1){std::swap(left[i],right[i]);continue;}
   const double a=(current[0]*l+current[1]*r)*current[2],b=(current[1]*l+current[0]*r)*current[2];
   if(!std::isfinite(a)||!std::isfinite(b)||std::abs(a)>std::numeric_limits<float>::max()||std::abs(b)>std::numeric_limits<float>::max())left[i]=right[i]=0;
   else {left[i]=float(a);right[i]=float(b);}
  }
 }
private:
 static std::array<double,3> coefficients(StereoFieldSettings s) noexcept {
  const double w=s.widthPercent/100.;
  const double a=w<=1?.5*(1+w):.5*(1+1/w);
  const double b=w<=1?1-a:a-1;
  const double gain=linearTrim(s.gainDb);
  return s.swapChannels?std::array<double,3>{b,a,gain}:std::array<double,3>{a,b,gain};
 }
 static void write(uint8_t* b,uint32_t v) noexcept {for(int i=0;i<4;++i)b[i]=uint8_t(v>>(i*8));}
 static uint32_t read(const uint8_t* b) noexcept {uint32_t v=0;for(int i=0;i<4;++i)v|=uint32_t(b[i])<<(i*8);return v;}
 StereoFieldSettings target{};std::array<double,3> current{1,0,1},destination{1,0,1},step{};
 int ramp=1,remaining=0;bool ready=false;
};
}
