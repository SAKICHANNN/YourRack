#include "transport/AsioSampleCodec.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

namespace
{
using Codec = aura::AsioSampleCodec;
unsigned count=0,failed=0;
void check(const std::string& name,bool ok)
{ ++count; if(!ok){++failed;std::cerr<<"FAIL "<<name<<'\n';} }
// Test construction from independent literal words, never encode-decode roundtrip.
void put(std::byte* p,uint64_t word,unsigned width,bool big)
{for(unsigned n=0;n<width;++n)p[big?width-1-n:n]=std::byte((word>>(n*8))&255);}
void integerVectors()
{
 for(auto geometry:{std::array<unsigned,2>{16,16},{24,24},{32,32},{32,16},{32,18},{32,20},{32,24}})
 for(bool big:{false,true})
 {
  const auto bits=geometry[1],width=geometry[0]/8;const int64_t unit=int64_t(1)<<(bits-1);
  const std::array<int64_t,7> codes{-unit,-unit/2,-1,0,1,unit/2,unit-1};
  std::array<std::byte,58> l{},r{};l.fill(std::byte(0xa5));r.fill(std::byte(0x5a));
  for(size_t n=0;n<codes.size();++n){put(l.data()+1+n*width,uint64_t(codes[n]),width,big);put(r.data()+1+n*width,uint64_t(codes[6-n]),width,big);}
  const auto originalL=l,originalR=r;const void* native[]{l.data()+1,r.data()+1};
  std::array<float,9> a{},b{};a.fill(9);b.fill(9);float* out[]{a.data()+1,b.data()+1};
  Codec codec;bool ok=codec.prepare({geometry[0],bits,false,big,geometry[0]!=bits},false,7)&&codec.decode(native,out,7);
  for(size_t n=0;n<codes.size();++n)ok &= a[n+1]==float(double(codes[n])/double(unit))&&b[n+1]==float(double(codes[6-n])/double(unit));
  const auto label=std::to_string(bits)+"/"+std::to_string(geometry[0])+(big?" BE":" LE");
  check(label+" endpoints sign and least bit at graph float boundary",ok);
  check(label+" native source immutable unaligned guard and no clipping",l==originalL&&r==originalR&&a[0]==9&&a[8]==9&&b[0]==9&&b[8]==9&&codec.statistics().clippedSamples==0);
 }
}
void floatingVectors()
{
 constexpr std::array<uint32_t,8> w32{0,0x80000000,0x3f800000,0xbf000000,1,0x80000001,0x7f7fffff,0xff7fffff};
 constexpr std::array<uint64_t,8> w64{0,0x8000000000000000ULL,0x3ff0000000000000ULL,0xbfe0000000000000ULL,0x36a0000000000000ULL,0xb6a0000000000000ULL,0x47efffffe0000000ULL,0xc7efffffe0000000ULL};
 for(unsigned width:{4u,8u})for(bool big:{false,true})
 {
  std::array<std::byte,66> l{},r{};l.fill(std::byte(0xa5));r.fill(std::byte(0x5a));
  for(size_t n=0;n<w32.size();++n){put(l.data()+1+n*width,width==4?w32[n]:w64[n],width,big);put(r.data()+1+n*width,width==4?w32[7-n]:w64[7-n],width,big);}
  const auto originalL=l,originalR=r;const void* native[]{l.data()+1,r.data()+1};std::array<float,8>a{},b{};float* out[]{a.data(),b.data()};
  Codec codec;bool ok=codec.prepare({width*8,width*8,true,big,false},false,8)&&codec.decode(native,out,8);
  for(size_t n=0;n<w32.size();++n)ok &= std::bit_cast<uint32_t>(a[n])==w32[n]&&std::bit_cast<uint32_t>(b[n])==w32[7-n];
  check("IEEE"+std::to_string(width*8)+(big?" BE":" LE")+" signed zero subnormal and finite extremes",ok&&l==originalL&&r==originalR);
 }
}
void invalidCalls()
{
 Codec codec;std::array<std::byte,64> l{},r{};std::array<float,8>a{},b{};a.fill(9);b.fill(9);
 const void* native[]{l.data(),r.data()};float* out[]{a.data(),b.data()};
 check("unprepared decode refuses without output mutation",!codec.decode(native,out,8)&&a[0]==9&&b[7]==9);
 codec.prepare({32,32,true,false,false},false,8);
 for(auto word:{uint64_t(0x7fc00000),uint64_t(0x7f800000),uint64_t(0xff800000)})
 {
  r.fill(std::byte(0));put(r.data()+7*4,word,4,false);const auto original=r;a.fill(9);b.fill(9);
  check("last right-channel invalid IEEE sample clears whole disjoint result",!codec.decode(native,out,8)&&codec.lastError()==Codec::Error::nonFinite
   &&std::all_of(a.begin(),a.end(),[](float x){return x==0;})&&std::all_of(b.begin(),b.end(),[](float x){return x==0;})&&r==original);
 }
 codec.prepare({64,64,true,false,false},false,8);r.fill(std::byte(0));put(r.data()+7*8,0x7fefffffffffffffULL,8,false);a.fill(9);b.fill(9);const auto huge=r;
 check("finite double outside float range rejects without clipping input",!codec.decode(native,out,8)&&codec.lastError()==Codec::Error::outOfRange&&a[0]==0&&b[7]==0&&r==huge&&codec.statistics().nonFiniteSamples==0);
 codec.prepare({32,24,false,false,true},false,8);r.fill(std::byte(0));put(r.data()+7*4,0x00800000,4,false);const auto malformed=r;
 check("non sign-extended partial native integer rejects atomically",!codec.decode(native,out,8)&&codec.lastError()==Codec::Error::invalidSample&&a[0]==0&&r==malformed);
 codec.prepare({32,32,true,false,false},false,8);r.fill(std::byte(0));a.fill(9);b.fill(9);
 check("null pointer array rejects without mutation",!codec.decode(nullptr,out,8)&&a[0]==9&&!codec.decode(native,nullptr,8));
 const void* missing[]{l.data(),nullptr};
 check("missing source plane rejects without mutation",!codec.decode(missing,out,8)&&a[0]==9&&b[7]==9);
 float* same[]{a.data(),a.data()};
 check("overlapping float destinations reject without writing",!codec.decode(native,same,8)&&codec.lastError()==Codec::Error::overlappingBuffers&&a[0]==9);
 alignas(float) std::array<std::byte,64> alias{};alias.fill(std::byte(0xa5));const auto untouched=alias;
 const void* aliasIn[]{alias.data(),r.data()};float* aliasOut[]{reinterpret_cast<float*>(alias.data()),b.data()};
 check("native/output alias rejection cannot silence driver-owned input",!codec.decode(aliasIn,aliasOut,8)&&codec.lastError()==Codec::Error::overlappingBuffers&&alias==untouched&&b[0]==9);
 check("over capacity refuses without writing bounded inputs or outputs",!codec.decode(native,out,9)&&a[0]==9&&b[7]==9);
 const void* shared[]{l.data(),l.data()};
 check("shared read-only native planes are legal",codec.decode(shared,out,8)&&a==b);
 check("zero-frame request needs no payload",codec.decode(native,out,0));
 // A signed partial format must preserve full 24-bit programme codes exactly
 // across different callback partitions, not average away least significant bits.
 codec.prepare({32,24,false,false,true},false,8);l.fill(std::byte(0));r.fill(std::byte(0));
 for(unsigned n=0;n<8;++n){put(l.data()+n*4,uint64_t(int64_t(n)-4),4,false);put(r.data()+n*4,uint64_t(4-int64_t(n)),4,false);}
 codec.decode(native,out,8);const auto allA=a,allB=b;std::array<float,8>splitA{},splitB{};bool split=true;
 for(unsigned n=0;n<8;n+=2){const void* in[]{l.data()+n*4,r.data()+n*4};float* dest[]{splitA.data()+n,splitB.data()+n};split &= codec.decode(in,dest,2);}
 check("native input decode is callback-partition invariant",split&&splitA==allA&&splitB==allB);
}
}
int main()
{
 integerVectors();floatingVectors();invalidCalls();
 std::cout<<"{\"checks\":"<<count<<",\"failed\":"<<failed<<",\"scope\":\"Portable native-input representation boundary only; no driver or system audio qualification\"}\n";
 return failed?1:0;
}
