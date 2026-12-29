#include "transport/PcmCodec.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace
{
using Codec=aura::PcmCodec;
struct Result{std::string name;bool passed;double value,limit;};
std::vector<Result> results;
void check(std::string name,bool passed,double value=0,double limit=0){results.push_back({std::move(name),passed,value,limit});}
Codec::Format format(int container,int valid,Codec::Type type=Codec::Type::signedInteger)
{return {48000,2,(uint16_t)container,(uint16_t)valid,(uint16_t)(container/4),type};}
uint32_t word(const std::byte* p,int bytes){uint32_t x=0;for(int n=0;n<bytes;++n)x|=(uint32_t)std::to_integer<unsigned char>(p[n])<<(8*n);return x;}
void put(std::byte* p,int bytes,uint32_t x){for(int n=0;n<bytes;++n)p[n]=std::byte((x>>(8*n))&255);}
void formats()
{
    Codec codec;auto f=format(16,16);check("valid PCM16 format",codec.prepare(f));
    f.channels=1;check("reject mono",!codec.prepare(f));f=format(24,24);f.blockAlign=8;check("reject incorrect block align",!codec.prepare(f));
    f=format(32,18);check("reject unsupported valid-bit depth",!codec.prepare(f));f=format(20,20);check("reject non-byte container",!codec.prepare(f));
    f=format(32,32,Codec::Type::float32);f.validBits=24;check("reject padded float format",!codec.prepare(f));
    f=format(32,32,Codec::Type::float32);check("reject float dither",!codec.prepare(f,Codec::Dither::tpdf));
    check("reject zero seed",!codec.prepare(format(16,16),Codec::Dither::tpdf,0));
    f=format(16,16);f.sampleRate=0;check("reject invalid sample rate",!codec.prepare(f));
}
void integer(Codec::Format f)
{
    const auto name=std::to_string(f.validBits)+" in "+std::to_string(f.containerBits);
    Codec c;c.prepare(f);const int width=f.containerBits/8;const int64_t scale=int64_t(1)<<(f.validBits-1);
    const std::array<int64_t,7> codes{-scale,-scale+1,-1,0,1,scale-2,scale-1};
    std::vector<std::byte> storage(codes.size()*f.blockAlign+2,std::byte(0xa5));
    auto packed=std::span<std::byte>(storage.data()+1,storage.size()-2);
    for(size_t n=0;n<codes.size();++n)for(int channel=0;channel<2;++channel)put(packed.data()+n*f.blockAlign+(size_t)channel*width,width,(uint32_t)codes[n]<<(f.containerBits-f.validBits));
    std::vector<float> l(codes.size()),r(codes.size());bool decoded=c.decode(packed,l,r),values=true;
    for(size_t n=0;n<codes.size();++n)values&=l[n]==(float)((double)codes[n]/(double)scale)&&r[n]==l[n];
    check(name+" code values and signed extension unaligned",decoded&&values);
    check(name+" decode guard bytes",storage.front()==std::byte(0xa5)&&storage.back()==std::byte(0xa5));
    const float halfLsb = std::ldexp(0.5f, 1 - int(f.validBits));
    const std::array<float,10> a{-1,-.5f,0,.5f,1,-2,2,
        halfLsb, std::nextafter(halfLsb, 0.0f), std::nextafter(halfLsb, 1.0f)};
    auto b = a;
    for (size_t n = 7; n < a.size(); ++n) b[n] = -a[n];
    std::vector<std::byte> encoded(a.size()*f.blockAlign+2,std::byte(0xa5));auto body=std::span<std::byte>(encoded.data()+1,encoded.size()-2);
    bool success=c.encode(a,b,body),codeMatch=true;
    const std::array<int64_t,10> expected{-scale,-scale/2,0,scale/2,scale-1,-scale,scale-1,1,0,1};
    const uint32_t mask=f.containerBits==32?0xffffffffu:((uint32_t(1)<<f.containerBits)-1);
    for(size_t n=0;n<a.size();++n)for(int channel=0;channel<2;++channel)
    {auto e=expected[n];if(n>=7&&channel==1)e=-e;codeMatch&=word(body.data()+n*f.blockAlign+(size_t)channel*width,width)==(((uint32_t)e<<(f.containerBits-f.validBits))&mask);}
    check(name+" clipping endpoints, half ties away from zero, and adjacent values",success&&codeMatch);
    check(name+" clipped sample statistics",c.statistics().clippedSamples==6,(double)c.statistics().clippedSamples,6);
    check(name+" encode guard bytes",encoded.front()==std::byte(0xa5)&&encoded.back()==std::byte(0xa5));
    constexpr size_t count=65536;std::vector<float> input(count),other(count),out(count),outRight(count);std::mt19937 random(12345);
    std::uniform_real_distribution<float> distribution(-.999f,.999f);for(size_t n=0;n<count;++n){input[n]=distribution(random);other[n]=distribution(random);}
    std::vector<std::byte> bytes(count*f.blockAlign);c.prepare(f);bool roundtrip=c.encode(input,other,bytes)&&c.decode(bytes,out,outRight);double error=0;
    for(size_t n=0;n<count;++n){error=std::max(error,std::abs((double)out[n]-input[n]));error=std::max(error,std::abs((double)outRight[n]-other[n]));}
    check(name+" random roundtrip <= half LSB",roundtrip&&error<=.5/(double)scale,error,.5/(double)scale);
    std::fill(input.begin(),input.end(),0.0f);std::fill(other.begin(),other.end(),0.0f);c.encode(input,other,bytes);
    bool zero=true;for(auto byte:bytes)zero&=byte==std::byte(0);check(name+" silence without dither exact zero",zero);
    if(f.containerBits>f.validBits)
    {
        for(unsigned bit=0;bit<unsigned(f.containerBits-f.validBits);++bit)
        {
            std::fill(bytes.begin(),bytes.end(),std::byte(0));put(bytes.data(),width,uint32_t(1)<<bit);
            std::fill(out.begin(),out.end(),9.0f);std::fill(outRight.begin(),outRight.end(),9.0f);
            bool rejected=!c.decode(bytes,out,outRight);bool silent=true;for(auto v:out)silent&=v==0;for(auto v:outRight)silent&=v==0;
            check(name+" nonzero padding bit "+std::to_string(bit)+" rejects whole block",rejected&&silent&&c.statistics().invalidPaddingSamples==bit+1,(double)c.statistics().invalidPaddingSamples,bit+1);
        }
    }
}
void floatsAndInvalid()
{
    Codec c;auto f=format(32,32,Codec::Type::float32);c.prepare(f);
    const std::array<uint32_t,10> patterns{0,0x80000000u,1,0x80000001u,0x007fffffu,0x807fffffu,0x3f800000u,0xbf800000u,0x7f7fffffu,0xff7fffffu};
    std::array<float,patterns.size()> l{},r{},out{},outR{};for(size_t n=0;n<l.size();++n){l[n]=std::bit_cast<float>(patterns[n]);r[n]=l[n];}
    std::array<std::byte,patterns.size()*8+2> bytes;bytes.fill(std::byte(0xa5));auto body=std::span<std::byte>(bytes.data()+1,bytes.size()-2);
    bool ok=c.encode(l,r,body)&&c.decode(body,out,outR),equal=true;for(size_t n=0;n<l.size();++n)equal&=std::bit_cast<uint32_t>(out[n])==patterns[n]&&std::bit_cast<uint32_t>(outR[n])==patterns[n];
    check("finite float32 bit exact including signed zero/subnormal/extremes",ok&&equal);
    check("float32 unaligned guard bytes",bytes.front()==std::byte(0xa5)&&bytes.back()==std::byte(0xa5));
    l[1]=std::numeric_limits<float>::quiet_NaN();r[2]=std::numeric_limits<float>::infinity();bool rejected=!c.encode(l,r,body);bool zero=true;for(auto v:body)zero&=v==std::byte(0);
    check("encode NaN Inf fails closed and counts all",rejected&&zero&&c.statistics().nonFiniteSamples==2,(double)c.statistics().nonFiniteSamples,2);
    put(body.data(),4,0x7f800000);put(body.data()+body.size()-4,4,0x7fc00000);
    put(body.data()+8,4,0x3f800000);
    rejected=!c.decode(body,out,outR);zero=true;for(float v:out)zero&=v==0;for(float v:outR)zero&=v==0;
    check("decode NaN Inf clears valid intervening samples and counts both ends",rejected&&zero&&c.statistics().nonFiniteSamples==4,(double)c.statistics().nonFiniteSamples,4);
    std::array<float,16> aligned{};auto asBytes=std::as_writable_bytes(std::span<float>(aligned));
    check("encode interleaved inplace rejected",!c.encode(std::span<const float>(aligned.data(),4),std::span<const float>(aligned.data()+8,4),asBytes)&&c.lastError()==Codec::Error::overlappingBuffers);
    check("decode interleaved inplace rejected",!c.decode(asBytes,std::span<float>(aligned.data(),4),std::span<float>(aligned.data()+8,4))&&c.lastError()==Codec::Error::overlappingBuffers);
    check("planar channel overlap rejected",!c.encode(l,l,body)&&c.lastError()==Codec::Error::overlappingBuffers);
    check("short destination rejected",!c.encode(l,r,body.first(1))&&c.lastError()==Codec::Error::invalidBuffer);
}
void surround()
{
    constexpr auto policy=Codec::DecodePolicy::surroundToStereo;
    const std::array<Codec::Format,7> representations{format(32,32,Codec::Type::float32),format(16,16),
        format(24,20),format(24,24),format(32,20),format(32,24),format(32,32)};
    const std::array<std::pair<uint16_t,uint32_t>,11> layouts{{
        {3,0x0b},{3,0x07},{4,0x33},{4,0x107},{5,0x3b},{5,0x37},{5,0x607},
        {6,0x3f},{6,0x60f},{7,0x70f},{8,0x63f}}};
    for(const auto& representation:representations)for(const auto& [channels,mask]:layouts)
    {
        auto f=representation;f.channels=channels;f.channelMask=mask;f.blockAlign=uint16_t(channels*(f.containerBits/8));
        const auto prefix=std::to_string(channels)+"ch mask"+std::to_string(mask)+" "
            +(f.type==Codec::Type::float32?"float ":"PCM ")+std::to_string(f.validBits)+"/"+std::to_string(f.containerBits)+" ";
        const unsigned width=f.containerBits/8;
        auto writeSample=[&](std::byte* destination,long double value)
        {
            if(f.type==Codec::Type::float32)put(destination,4,std::bit_cast<uint32_t>(float(value)));
            else
            {
                const auto code=static_cast<int64_t>(value*std::ldexp(1.0L,f.validBits-1));
                put(destination,int(width),uint32_t(code)<<(f.containerBits-f.validBits));
            }
        };
        // Oracle uses speaker membership and long-double arithmetic, rather
        // than asking the codec for its coefficients or reusing its matrix.
        std::array<uint32_t,8> speakers{};
        unsigned slot = 0;
        for (unsigned bit = 0; bit < 18; ++bit)
            if (mask & (1u << bit)) speakers[slot++] = 1u << bit;
        constexpr uint32_t surroundLeft = 0x314, surroundRight = 0x524; // centre, rear centre and same-side surrounds
        const long double q=std::sqrt(0.5L);
        auto coefficient=[&](unsigned channel,bool right)
        {
            const auto contribution = right ? surroundRight : surroundLeft;
            const auto divisor = 1 + std::popcount(mask & contribution) * q;
            if(speakers[channel] == (right ? 2u : 1u))return 1/divisor;
            if(speakers[channel] & contribution)return q/divisor;
            return 0.0L;
        };
        const size_t frames=size_t(channels)*2;
        std::vector<std::byte> storage(frames*f.blockAlign+2,std::byte(0));
        storage.front()=storage.back()=std::byte(0xa5);
        auto packed=std::span<std::byte>(storage.data()+1,frames*f.blockAlign);
        for(unsigned channel=0;channel<channels;++channel)for(unsigned sign=0;sign<2;++sign)
            writeSample(packed.data()+(channel*2+sign)*f.blockAlign+channel*width,sign?-.5L:.5L);
        Codec codec;
        check(prefix+"default policy rejects surround",!codec.prepare(f));
        const bool prepared=codec.prepare(f,Codec::Dither::off,1,65536,policy);
        check(prefix+"explicit policy admits exact layout",prepared&&codec.format().channels==channels&&codec.format().channelMask==mask);
        std::vector<float> l(frames+2,9),r(frames+2,9),chunkL(frames),chunkR(frames);
        auto left=std::span<float>(l.data()+1,frames),right=std::span<float>(r.data()+1,frames);
        bool ok=codec.decode(packed,left,right);double error=0;
        for(unsigned channel=0;channel<channels;++channel)for(unsigned sign=0;sign<2;++sign)
        {
            const auto frame=channel*2+sign;const long double amplitude=sign?-.5L:.5L;
            error=std::max(error,std::abs(double(left[frame])-double(amplitude*coefficient(channel,false))));
            error=std::max(error,std::abs(double(right[frame])-double(amplitude*coefficient(channel,true))));
        }
        check(prefix+"independent positive/negative impulse for every speaker including omitted LFE",ok&&error<4e-8,error,4e-8);
        check(prefix+"unaligned packed and planar guard samples unchanged",storage.front()==std::byte(0xa5)&&storage.back()==std::byte(0xa5)
            &&l.front()==9&&l.back()==9&&r.front()==9&&r.back()==9);
        Codec chunked;bool chunkOk=chunked.prepare(f,Codec::Dither::off,1,65536,policy);
        for(size_t offset=0;offset<frames;offset+=3)
        {
            const auto count=std::min<size_t>(3,frames-offset);
            chunkOk&=chunked.decode(packed.subspan(offset*f.blockAlign,count*f.blockAlign),
                std::span<float>(chunkL).subspan(offset,count),std::span<float>(chunkR).subspan(offset,count));
        }
        for(size_t n=0;n<frames;++n)chunkOk&=std::bit_cast<uint32_t>(chunkL[n])==std::bit_cast<uint32_t>(left[n])
            &&std::bit_cast<uint32_t>(chunkR[n])==std::bit_cast<uint32_t>(right[n]);
        check(prefix+"chunk boundaries do not change decoded samples",chunkOk);
        std::vector<std::byte> bound(2*f.blockAlign);
        const long double positive=f.type==Codec::Type::float32?1.0L:1.0L-std::ldexp(1.0L,1-f.validBits);
        for(unsigned channel=0;channel<channels;++channel)
        {
            writeSample(bound.data()+channel*width,positive);
            writeSample(bound.data()+f.blockAlign+channel*width,-1);
        }
        std::array<float,2> boundL{},boundR{};
        ok=codec.decode(bound,boundL,boundR);
        check(prefix+"coherent full-scale rows stay bounded with fixed headroom",ok
            &&std::isfinite(boundL[0])&&std::isfinite(boundR[0])&&boundL[0]<=1&&boundR[0]<=1
            &&std::abs(double(boundL[0])-double(positive))<4e-8&&std::abs(double(boundR[0])-double(positive))<4e-8
            &&boundL[1]==-1&&boundR[1]==-1);
        // Unequal, partly antiphase channels exercise simultaneous summation.
        const std::array<long double,8> samples{.5L,-.75L,-.25L,.875L,.125L,.375L,-.5L,.25L};
        long double expectedL=0,expectedR=0;
        for(unsigned channel=0;channel<channels;++channel)
        {
            writeSample(bound.data()+channel*width,samples[channel]);
            expectedL+=samples[channel]*coefficient(channel,false);expectedR+=samples[channel]*coefficient(channel,true);
        }
        ok=codec.decode(std::span<const std::byte>(bound).first(f.blockAlign),std::span<float>(boundL).first(1),std::span<float>(boundR).first(1));
        check(prefix+"unequal antiphase inputs follow independent speaker sum",ok&&std::abs(double(boundL[0])-double(expectedL))<4e-8
            &&std::abs(double(boundR[0])-double(expectedR))<4e-8);
        if(f.type==Codec::Type::float32||f.validBits<f.containerBits)
        {
            std::fill(bound.begin(),bound.end(),std::byte(0));
            const bool floating=f.type==Codec::Type::float32;
            const unsigned invalidChannel = (mask & 0x08) ? unsigned(std::popcount(mask & 0x07)) : channels - 1u;
            put(bound.data()+invalidChannel*width,int(width),floating?0x7f800000u:1u);
            put(bound.data()+f.blockAlign+invalidChannel*width,int(width),floating?0x7fc00000u:1u);
            boundL.fill(9);boundR.fill(9);
            const bool rejected=!codec.decode(bound,boundL,boundR);
            check(prefix+"invalid speaker samples fail the entire payload, including omitted LFE when present",rejected
                &&codec.lastError()==(floating?Codec::Error::nonFinite:Codec::Error::invalidPadding)
                &&(floating?codec.statistics().nonFiniteSamples:codec.statistics().invalidPaddingSamples)==2
                &&boundL[0]==0&&boundL[1]==0&&boundR[0]==0&&boundR[1]==0);
        }
        std::fill(bound.begin(),bound.end(),std::byte(0xa5));
        check(prefix+"encode refuses prepared surround without modifying packed destination",!codec.encode(boundL,boundR,bound)
            &&codec.lastError()==Codec::Error::invalidFormat&&std::all_of(bound.begin(),bound.end(),[](std::byte b){return b==std::byte(0xa5);}));
        check(prefix+"surround dither request is rejected",!codec.prepare(f,Codec::Dither::tpdf,1,65536,policy));
        if(f.type==Codec::Type::float32)
        {
            codec.prepare(f,Codec::Dither::off,1,65536,policy);
            for(unsigned channel=0;channel<channels;++channel)
            {
                writeSample(bound.data()+channel*width,std::numeric_limits<float>::max());
                writeSample(bound.data()+f.blockAlign+channel*width,-std::numeric_limits<float>::max());
            }
            check(prefix+"finite float extremes remain finite without clipping",codec.decode(bound,boundL,boundR)
                &&boundL[0]==std::numeric_limits<float>::max()&&boundR[0]==std::numeric_limits<float>::max()
                &&boundL[1]==-std::numeric_limits<float>::max()&&boundR[1]==-std::numeric_limits<float>::max());
        }
    }
    Codec codec;auto f=format(32,32,Codec::Type::float32);
    for(const auto& [channels,mask]:std::array<std::pair<uint16_t,uint32_t>,9>{{{6,0},{6,3},{6,0x63f},{8,0x3f},{8,0xff},{8,0},{4,0x0b},{3,0x33},{2,0x30}}})
    {
        f.channels=channels;f.channelMask=mask;f.blockAlign=uint16_t(channels*4);
        check("explicit downmix rejects unknown or mismatched layout "+std::to_string(channels)+"/"+std::to_string(mask),!codec.prepare(f,Codec::Dither::off,1,65536,policy));
    }
    f=format(32,32,Codec::Type::float32);
    check("invalid decode policy rejects even stereo",!codec.prepare(f,Codec::Dither::off,1,65536,static_cast<Codec::DecodePolicy>(99)));
    for(const auto& representation:representations)for(const uint32_t mask:{0u,3u})
    {
        f=representation;f.channelMask=mask;const unsigned width=f.containerBits/8;
        std::array<std::byte,64> bytes{};
        constexpr std::array<uint32_t,8> patterns{0,0x80000000u,1,0x80000001u,0x7f7fffffu,0xff7fffffu,0x3f000000u,0xbf000000u};
        const int64_t scale=int64_t(1)<<(f.validBits-1);
        const std::array<int64_t,8> codes{-scale,-scale+1,-1,0,1,scale/2,scale-2,scale-1};
        for(size_t n=0;n<8;++n)for(unsigned channel=0;channel<2;++channel)
        {
            const auto index=channel?7-n:n;
            const auto bits=f.type==Codec::Type::float32?patterns[index]:uint32_t(codes[index])<<(f.containerBits-f.validBits);
            put(bytes.data()+n*f.blockAlign+channel*width,int(width),bits);
        }
        Codec legacy,optional;std::array<float,8> a{},b{},c{},d{};
        bool same=legacy.prepare(f)&&optional.prepare(f,Codec::Dither::off,1,65536,policy)
            &&legacy.decode(bytes,a,b)&&optional.decode(bytes,c,d);
        for(size_t n=0;n<8;++n)same&=std::bit_cast<uint32_t>(a[n])==std::bit_cast<uint32_t>(c[n])
            &&std::bit_cast<uint32_t>(b[n])==std::bit_cast<uint32_t>(d[n]);
        check("stereo downmix opt-in preserves every sample bit for "+std::to_string(f.validBits)+"/"+std::to_string(f.containerBits)
            +(f.type==Codec::Type::float32?" float":" PCM")+" mask"+std::to_string(mask),same);
    }
}
void dither(Codec::Format f)
{
    const auto prefix=std::to_string(f.validBits)+" in "+std::to_string(f.containerBits)+" ";
    auto record=[&](const char* name,bool passed,double value=0,double limit=0){check(prefix+name,passed,value,limit);};
    constexpr size_t count=1000000;const double scale=std::ldexp(1.0,f.validBits-1);
    std::vector<float> l(count,(float)(.25/scale)),r=l,out(count),outR(count);
    std::vector<std::byte> a(count*f.blockAlign),b(count*f.blockAlign),different(count*f.blockAlign);Codec c,replay,other,decoder;
    bool ok=c.prepare(f,Codec::Dither::tpdf,1234,count)&&replay.prepare(f,Codec::Dither::tpdf,1234,count)&&other.prepare(f,Codec::Dither::tpdf,9876,count)&&decoder.prepare(f,Codec::Dither::off,1,count);
    ok&=c.encode(l,r,a)&&replay.encode(l,r,b)&&other.encode(l,r,different)&&decoder.decode(a,out,outR);
    record("TPDF fixed seed exact replay",ok&&a==b);record("TPDF different seeds differ",ok&&a!=different);
    replay.prepare(f,Codec::Dither::tpdf,1234,count);
    bool chunked=true;
    for(size_t offset=0;offset<count;)
    {
        const size_t frames=std::min<size_t>(127,count-offset);
        chunked&=replay.encode(std::span<const float>(l).subspan(offset,frames),std::span<const float>(r).subspan(offset,frames),std::span<std::byte>(b).subspan(offset*f.blockAlign,frames*f.blockAlign));
        offset+=frames;
    }
    record("TPDF seed replay independent of callback block size",chunked&&a==b);
    double meanL=0,meanR=0,squareL=0,squareR=0,cross=0;
    for(size_t n=0;n<count;++n){const double x=out[n]*scale-.25,y=outR[n]*scale-.25;meanL+=x;meanR+=y;squareL+=x*x;squareR+=y*y;cross+=x*y;}
    meanL/=count;meanR/=count;squareL/=count;squareR/=count;cross/=count;
    const double correlation=(cross-meanL*meanR)/std::sqrt((squareL-meanL*meanL)*(squareR-meanR*meanR));
    record("TPDF left mean error LSB",ok&&std::abs(meanL)<.01,meanL,.01);record("TPDF right mean error LSB",ok&&std::abs(meanR)<.01,meanR,.01);
    record("TPDF left RMS error theoretical 0.5 LSB",ok&&std::sqrt(squareL)>.49&&std::sqrt(squareL)<.51,std::sqrt(squareL),.5);
    record("TPDF right RMS error theoretical 0.5 LSB",ok&&std::sqrt(squareR)>.49&&std::sqrt(squareR)<.51,std::sqrt(squareR),.5);
    record("TPDF independent channel correlation",ok&&std::abs(correlation)<.01,correlation,.01);
}

void rejectedDitherBlock(Codec::Format format)
{
    Codec trial, reference;
    const auto name = std::to_string(format.validBits) + " in " + std::to_string(format.containerBits);
    const bool prepared = trial.prepare(format, Codec::Dither::tpdf, 97)
        && reference.prepare(format, Codec::Dither::tpdf, 97);
    const float nearZero = std::ldexp(.25f, 1 - int(format.validBits));
    const std::array<float, 4> cleanLeft{nearZero, -nearZero, nearZero, -nearZero};
    const std::array<float, 4> cleanRight{-nearZero, nearZero, -nearZero, nearZero};
    auto rejectedLeft = cleanLeft;
    auto rejectedRight = cleanRight;
    rejectedLeft[1] = 2.f;
    rejectedLeft[3] = std::numeric_limits<float>::infinity();
    rejectedRight[2] = std::numeric_limits<float>::quiet_NaN();
    constexpr auto sentinel = std::byte(0xa5);
    std::vector<std::byte> bytes(cleanLeft.size() * format.blockAlign + 2, sentinel);
    const auto payload = std::span(bytes).subspan(1, bytes.size() - 2);
    uint32_t activity = 123;
    const bool rejected = prepared && !trial.encode(rejectedLeft, rejectedRight, payload, &activity);
    const auto stats = trial.statistics();
    check(name + " late invalid integer samples silence the whole block without committing clips",
        rejected && activity == 0 && trial.lastError() == Codec::Error::nonFinite
        && stats.failedCalls == 1 && stats.nonFiniteSamples == 2 && stats.clippedSamples == 0
        && bytes.front() == sentinel && bytes.back() == sentinel
        && std::all_of(payload.begin(), payload.end(), [](auto byte) { return byte == std::byte{}; }));
    std::vector<std::byte> expected(payload.size());
    check(name + " rejected block preserves both TPDF sequences",
        prepared && reference.encode(cleanLeft, cleanRight, expected) && trial.encode(cleanLeft, cleanRight, payload)
        && std::equal(payload.begin(), payload.end(), expected.begin(), expected.end()));
}
}
void encodedActivity()
{
    Codec codec;
    constexpr float floor = 1e-7f;
    const float justAbove = std::nextafter(floor, 1.f);
    const std::array<float, 4> floatingLeft{-0.f, -floor, -justAbove, 0.f};
    auto floatingRight = std::array<float, 4>{std::numeric_limits<float>::denorm_min(), floor, justAbove, .25f};
    std::array<std::byte, 34> floatingBytes{};
    floatingBytes.fill(std::byte(0xa5));
    auto floatPayload = std::span<std::byte>(floatingBytes).subspan(1, 32);
    uint32_t floatFrames = 0;
    check("FLOAT32 programme activity counts stereo frames strictly above the floor",
        codec.prepare(format(32, 32, Codec::Type::float32)) && codec.encode(floatingLeft, floatingRight, floatPayload, &floatFrames)
            && floatFrames == 2);
    floatingRight.back() = std::numeric_limits<float>::infinity();
    check("a rejected FLOAT32 frame clears prior encoded samples and the programme count",
        !codec.encode(floatingLeft, floatingRight, floatPayload, &floatFrames) && floatFrames == 0
            && std::all_of(floatPayload.begin(), floatPayload.end(), [](std::byte value) { return value == std::byte{}; })
            && floatingBytes.front() == std::byte(0xa5) && floatingBytes.back() == std::byte(0xa5));

    constexpr float quarterLsb = .25f / 32768.f;
    const std::array<float,4> left{quarterLsb, -.01f, 0.f, 0.f}, right{0.f, 0.f, .02f, -quarterLsb};
    std::array<std::byte,16> bytes{};
    uint32_t frames = 0;
    check("PCM16 activity excludes quantized silence and detects programme on either channel",
        codec.prepare(format(16,16)) && codec.encode(left,right,bytes,&frames) && frames==2);
    const std::array<float,256> silentLeft{}, silentRight{};
    std::array<std::byte,1024> dithered{};
    check("nonzero TPDF codes on digital silence do not count as encoded programme",
        codec.prepare(format(16,16),Codec::Dither::tpdf,27) && codec.encode(silentLeft,silentRight,dithered,&frames) && frames==0
            && std::any_of(dithered.begin(),dithered.end(),[](auto value){return value!=std::byte{};}));
    frames=99;
    check("a failed output encode cannot retain a programme count",
        !codec.encode(left,right,std::span<std::byte>(bytes).first(4),&frames) && frames==0);
}
int main()
{
    formats();integer(format(16,16));integer(format(24,24));integer(format(32,24));integer(format(32,32));integer(format(24,20));integer(format(32,20));floatsAndInvalid();surround();dither(format(16,16));dither(format(24,20));dither(format(32,20));encodedActivity();
    rejectedDitherBlock(format(16, 16));
    rejectedDitherBlock(format(24, 24));
    rejectedDitherBlock(format(32, 24));
    int failed=0;for(auto& r:results)if(!r.passed)++failed;
    std::cout<<std::setprecision(12)<<"{\n  \"failed\": "<<failed<<",\n  \"cases\": [\n";
    for(size_t i=0;i<results.size();++i){const auto& r=results[i];std::cout<<"    {\"name\": \""<<r.name<<"\", \"passed\": "<<(r.passed?"true":"false")<<", \"value\": "<<r.value<<", \"limit\": "<<r.limit<<"}"<<(i+1<results.size()?",":"")<<"\n";}
    std::cout<<"  ],\n  \"claimLimit\": \"Offline format and quantization tests only. PCM32 has more precision than planar float32, so arbitrary PCM32 code roundtrip cannot be bit exact. No device-format support or acoustic claim.\"\n}\n";return failed?1:0;
}
