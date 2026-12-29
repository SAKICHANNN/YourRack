#include "transport/AsioSampleCodec.h"
#include "transport/AsioReopenPolicy.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace
{
using Codec = aura::AsioSampleCodec;
unsigned failures = 0, checks = 0;
void check(const std::string& name, bool passed)
{
    ++checks;
    if (!passed) { ++failures; std::cerr << "FAIL: " << name << '\n'; }
}
bool zero(const std::byte* p, size_t size)
{
    return std::all_of(p, p + size, [](std::byte b) { return b == std::byte(0); });
}
bool bytesMatch(const std::byte* bytes, uint64_t word, unsigned width, bool big)
{
    // Compare actual byte addresses with a literal mathematical word oracle;
    // never decode with production code or rely on host endianness.
    for (unsigned i = 0; i < width; ++i)
        if (std::to_integer<unsigned>(bytes[i]) != unsigned((word >> (8 * (big ? width - 1 - i : i))) & 255)) return false;
    return true;
}
void integerVectors()
{
    struct Case { unsigned container, valid; std::array<uint32_t, 9> words; };
    const std::array<Case, 7> cases {{
        {16,16,{0x8000,0xc000,0xffff,0,1,0x4000,0x7fff,0x7fff,0x8000}},
        {24,24,{0x800000,0xc00000,0xffffff,0,1,0x400000,0x7fffff,0x7fffff,0x800000}},
        {32,32,{0x80000000,0xc0000000,0xffffffff,0,1,0x40000000,0x7fffffff,0x7fffffff,0x80000000}},
        {32,16,{0xffff8000,0xffffc000,0xffffffff,0,1,0x00004000,0x00007fff,0x00007fff,0xffff8000}},
        {32,18,{0xfffe0000,0xffff0000,0xffffffff,0,1,0x00010000,0x0001ffff,0x0001ffff,0xfffe0000}},
        {32,20,{0xfff80000,0xfffc0000,0xffffffff,0,1,0x00040000,0x0007ffff,0x0007ffff,0xfff80000}},
        {32,24,{0xff800000,0xffc00000,0xffffffff,0,1,0x00400000,0x007fffff,0x007fffff,0xff800000}}
    }};
    for (const auto& c : cases) for (const bool big : {false, true})
    {
        Codec codec;
        const Codec::Format f {c.container,c.valid,false,big,c.container != c.valid};
        const auto name = std::to_string(c.valid) + "/" + std::to_string(c.container) + (big ? " BE" : " LE");
        const float lsb = std::ldexp(1.0f, 1 - int(c.valid));
        std::array<float,9> left {-1,-.5f,-lsb,0,lsb,.5f,1,2,-2}, right {};
        std::reverse_copy(left.begin(),left.end(),right.begin());
        const float* inputs[2] {left.data(),right.data()};
        std::array<std::byte,74> l {}, r {}; l.fill(std::byte(0xa5)); r.fill(std::byte(0xa5));
        void* native[2] {l.data()+1,r.data()+1};
        bool ok = codec.prepare(f,false,9) && codec.encode(inputs,native,9);
        const unsigned width = c.container / 8;
        for (unsigned n = 0; n < 9; ++n)
            ok &= bytesMatch(l.data()+1+n*width,c.words[n],width,big)
                && bytesMatch(r.data()+1+n*width,c.words[8-n],width,big);
        check(name + " literal endpoints, LSB, sign extension, stereo ordering",ok);
        check(name + " native unaligned payload guard bytes",l[0]==std::byte(0xa5) && r[0]==std::byte(0xa5)
            && l[1+9*width]==std::byte(0xa5) && r[1+9*width]==std::byte(0xa5));
        check(name + " saturation accounting",codec.statistics().clippedSamples==6);
        left.fill(.5f*lsb); right.fill(-.5f*lsb);
        ok = codec.encode(inputs,native,9);
        for (unsigned n=0;n<9;++n)
            ok &= bytesMatch(l.data()+1+n*width,1,width,big)
                && bytesMatch(r.data()+1+n*width,0xffffffffffffffffULL,width,big);
        check(name + " exact positive and negative half LSB ties",ok);
        left.fill(std::numeric_limits<float>::max()); right.fill(-std::numeric_limits<float>::max());
        ok = codec.encode(inputs,native,9);
        for (unsigned n=0;n<9;++n)
            ok &= bytesMatch(l.data()+1+n*width,c.words[6],width,big)
                && bytesMatch(r.data()+1+n*width,c.words[0],width,big);
        check(name + " finite float extremes saturate without numeric conversion overflow",ok);
        left.fill(0); right.fill(0);
        check(name + " undithered silence",codec.encode(inputs,native,9)
            && zero(l.data()+1,9*width) && zero(r.data()+1,9*width));
    }
    // Asio's 18-bit layout specifically differs from WASAPI's left alignment:
    // +0.5 = 00 00 01 00; -0.5 = 00 00 ff ff in little-endian byte order.
    Codec codec; codec.prepare({32,18,false,false,true},false,1);
    float l=.5f,r=-.5f; const float* inputs[2] {&l,&r};
    std::array<std::byte,4> a{},b{}; void* native[2] {a.data(),b.data()};
    const std::array<std::byte,4> positive {std::byte(0),std::byte(0),std::byte(1),std::byte(0)};
    const std::array<std::byte,4> negative {std::byte(0),std::byte(0),std::byte(255),std::byte(255)};
    check("18-bit explicit four-byte oracle rejects left-shift confusion",codec.encode(inputs,native,1)&&a==positive&&b==negative);
}
void floatingVectors()
{
    constexpr std::array<uint32_t,8> binary32 {0,0x80000000,0x3f800000,0xbf000000,1,0x80000001,0x7f7fffff,0xff7fffff};
    constexpr std::array<uint64_t,8> binary64 {0,0x8000000000000000ULL,0x3ff0000000000000ULL,
        0xbfe0000000000000ULL,0x36a0000000000000ULL,0xb6a0000000000000ULL,0x47efffffe0000000ULL,0xc7efffffe0000000ULL};
    std::array<float,8> left{},right{};
    for(unsigned n=0;n<8;++n) {left[n]=std::bit_cast<float>(binary32[n]);right[n]=std::bit_cast<float>(binary32[7-n]);}
    const float* inputs[2] {left.data(),right.data()};
    for(unsigned width : {4u,8u}) for(bool big : {false,true})
    {
        Codec codec; std::array<std::byte,66> l{},r{}; l.fill(std::byte(0xa5));r.fill(std::byte(0xa5));
        void* native[2] {l.data()+1,r.data()+1};
        bool ok=codec.prepare({width*8,width*8,true,big,false},false,8)&&codec.encode(inputs,native,8);
        for(unsigned n=0;n<8;++n)
            ok &= bytesMatch(l.data()+1+n*width,width==4?uint64_t(binary32[n]):binary64[n],width,big)
                && bytesMatch(r.data()+1+n*width,width==4?uint64_t(binary32[7-n]):binary64[7-n],width,big);
        check("IEEE literal Float"+std::to_string(width*8)+(big?" BE":" LE")+" signs, subnormals, extremes",ok);
        check("floating guard bytes and no integer clipping",l[0]==std::byte(0xa5)&&r[0]==std::byte(0xa5)
            &&l[1+8*width]==std::byte(0xa5)&&r[1+8*width]==std::byte(0xa5)&&codec.statistics().clippedSamples==0);
    }
}
void invalidCalls()
{
    Codec codec;
    for (const auto f : {Codec::Format{32,18,false,false,false}, {24,20,false,false,true},
        {64,64,false,false,false}, {32,24,true,false,false}, {16,16,true,false,false}, {0,0,false,false,false}})
        check("reject malformed/unsupported format",!codec.prepare(f));
    check("reject floating dither",!codec.prepare({64,64,true,false,false},true));
    check("reject zero frame capacity",!codec.prepare({16,16,false,false,false},false,0));
    std::array<float,4> l{.1f,.2f,.3f,.4f},r=l;
    const float* input[2]{l.data(),r.data()};
    std::array<std::byte,34> a{},b{};void* native[2]{a.data()+1,b.data()+1};
    for(const auto f : {Codec::Format{16,16,false,false,false},{32,18,false,true,true},
        {32,32,true,false,false},{64,64,true,true,false}})
    {
        codec.prepare(f,false,4);a.fill(std::byte(0xa5));b.fill(std::byte(0xa5));
        l[3]=std::numeric_limits<float>::quiet_NaN();r[2]=std::numeric_limits<float>::infinity();r[3]=-std::numeric_limits<float>::infinity();
        const auto bytes=size_t(f.containerBits/8)*4;
        check("nonfinite anywhere silences both complete native payloads",!codec.encode(input,native,4)
            &&codec.lastError()==Codec::Error::nonFinite&&zero(a.data()+1,bytes)&&zero(b.data()+1,bytes)
            &&a[bytes+1]==std::byte(0xa5)&&b[bytes+1]==std::byte(0xa5)
            &&codec.statistics().nonFiniteSamples==3&&codec.statistics().failedCalls==1);
        l.fill(0);r.fill(0);
    }
    codec.prepare({16,16,false,false,false},false,4);
    a.fill(std::byte(0xa5));b.fill(std::byte(0xa5));
    check("null input array fails closed",!codec.encode(nullptr,native,4)&&zero(a.data()+1,8)&&zero(b.data()+1,8));
    const float* missing[2]{l.data(),nullptr};a.fill(std::byte(0xa5));b.fill(std::byte(0xa5));
    check("missing input channel fails closed",!codec.encode(missing,native,4)&&zero(a.data()+1,8)&&zero(b.data()+1,8));
    void* missingOutput[2]{a.data()+1,nullptr};a.fill(std::byte(0xa5));
    check("missing native channel silences available channel",!codec.encode(input,missingOutput,4)&&zero(a.data()+1,8));
    a.fill(std::byte(0xa5));b.fill(std::byte(0xa5));
    check("oversized block bounded to prepared capacity",!codec.encode(input,native,5)&&zero(a.data()+1,8)&&zero(b.data()+1,8)
        &&a[9]==std::byte(0xa5)&&b[9]==std::byte(0xa5));
    void* alias[2]{a.data()+1,a.data()+3};a.fill(std::byte(0xa5));
    check("overlapping native planes fail and silence union",!codec.encode(input,alias,4)
        &&codec.lastError()==Codec::Error::overlappingBuffers&&zero(a.data()+1,10)&&a[11]==std::byte(0xa5));
    l.fill(1);b.fill(std::byte(0xa5));void* inputAlias[2]{l.data(),b.data()+1};
    check("input/native alias fails closed",!codec.encode(input,inputAlias,4)&&codec.lastError()==Codec::Error::overlappingBuffers
        &&zero(reinterpret_cast<const std::byte*>(l.data()),8)&&zero(b.data()+1,8));
    alignas(float) std::array<std::byte,20> misaligned{};
    const float* badAlignment[2]{reinterpret_cast<float*>(misaligned.data()+1),r.data()};
    a.fill(std::byte(0xa5));b.fill(std::byte(0xa5));
    check("misaligned planar float rejects before reading",!codec.encode(badAlignment,native,4)&&zero(a.data()+1,8)&&zero(b.data()+1,8));
    check("empty payload succeeds",codec.encode(input,native,0)&&codec.lastError()==Codec::Error::none);
    check("valid encode recovers diagnostic but retains counters",codec.encode(input,native,4)&&codec.statistics().failedCalls==7);
    codec.prepare({32,18,false,false,false});
    check("failed prepare invalidates former format",!codec.encode(input,native,4)&&codec.lastError()==Codec::Error::invalidFormat);
}
void ditherProperties()
{
    constexpr uint32_t count=200000;
    std::vector<float> l(count,.25f/32768.0f),r=l;
    std::vector<std::byte> a(count*2),b(count*2),replayL(count*2),replayR(count*2);
    const float* input[2]{l.data(),r.data()};void* native[2]{a.data(),b.data()};
    Codec codec,second;
    uint32_t programmeFrames = count;
    check("sub-LSB input rounds to zero in undithered ASIO PCM16",
        codec.prepare({16,16,false,false,false},false,count) && codec.encode(input,native,count,&programmeFrames)
        && programmeFrames == 0 && zero(a.data(),a.size()) && zero(b.data(),b.size()));
    bool ok=codec.prepare({16,16,false,false,false},true,count)&&second.prepare({16,16,false,false,false},true,count)
        &&codec.encode(input,native,count,&programmeFrames);
    for(uint32_t offset=0;offset<count;)
    {
        const auto frames=std::min(127u,count-offset);
        const float* part[2]{l.data()+offset,r.data()+offset};
        void* destination[2]{replayL.data()+size_t(offset)*2,replayR.data()+size_t(offset)*2};
        ok &= second.encode(part,destination,frames);offset+=frames;
    }
    check("TPDF deterministic independent of block boundaries",ok&&a==replayL&&b==replayR);
    double sum[2]{},square[2]{},cross=0;bool bounded=true;unsigned negative=0,positive=0;
    uint32_t nonzeroFrames = 0;
    for(uint32_t n=0;n<count;++n)
    {
        nonzeroFrames += !zero(a.data()+size_t(n)*2,2) || !zero(b.data()+size_t(n)*2,2);
        double error[2]{};
        for(unsigned c=0;c<2;++c)
        {
            const auto* p=(c?b:a).data()+size_t(n)*2;
            const unsigned word=std::to_integer<unsigned>(p[0])|std::to_integer<unsigned>(p[1])*256;
            const int code=word>=32768?int(word)-65536:int(word);
            bounded &= code>=-1&&code<=1; if(code<0)++negative;if(code>0)++positive;
            error[c]=code-.25;sum[c]+=error[c];square[c]+=error[c]*error[c];
        }
        cross+=error[0]*error[1];
    }
    check("TPDF support includes both signs and remains bounded",bounded&&negative>1000&&positive>1000);
    for(unsigned c=0;c<2;++c)
        check("TPDF unbiased quantization and theoretical half-LSB RMS",std::abs(sum[c]/count)<.01
            &&std::sqrt(square[c]/count)>.49&&std::sqrt(square[c]/count)<.51);
    const double covariance=cross/count-(sum[0]/count)*(sum[1]/count);
    check("TPDF stereo streams decorrelated",std::abs(covariance)<.005&&a!=b);
    check("TPDF programme count matches native nonzero stereo frames under low-level input",
        programmeFrames == nonzeroFrames && nonzeroFrames > 0 && nonzeroFrames < count);
    std::fill(l.begin(),l.end(),0.f);
    std::fill(r.begin(),r.end(),0.f);
    check("ASIO PCM16 dither on digital silence does not count as programme",
        codec.encode(input,native,count,&programmeFrames) && programmeFrames == 0 && !zero(a.data(), a.size()));
    l[0] = std::numeric_limits<float>::quiet_NaN();
    programmeFrames = count;
    check("a rejected ASIO encoding clears the programme receipt",
        !codec.encode(input,native,count,&programmeFrames) && programmeFrames == 0);
    // Dither never changes exact endpoint saturation or float behavior.
    float x=-1,y=1;const float* endpoints[2]{&x,&y};std::array<std::byte,2> endL{},endR{};void* end[2]{endL.data(),endR.data()};
    check("TPDF exact full-scale endpoints retain saturation",codec.encode(endpoints,end,1)
        &&bytesMatch(endL.data(),0x8000,2,false)&&bytesMatch(endR.data(),0x7fff,2,false));
}
void reopenGuardPolicy()
{
    // SDK raw codes distinguish Int32LSB24 (27), Int32MSB24 (11),
    // full-width Int32LSB (18), and Float32LSB (19). No driver is loaded.
    const aura::AsioReopenGuard original{true,64,2048,512,-1,27};
    check("ASIO reopen accepts the original exact native observation",original.valid()
        &&original.matches(48000,48000,64,2048,512,-1,27,27));
    check("ASIO reopen rejects a changed current sample rate",
        !original.matches(44100,48000,64,2048,512,-1,27,27));
    check("ASIO reopen rejects a changed requested sample rate",
        !original.matches(48000,44100,64,2048,512,-1,27,27));
    check("ASIO reopen requires a positive rate",
        !original.matches(0,0,64,2048,512,-1,27,27));
    for(const auto rate : {std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),-std::numeric_limits<double>::infinity()})
        check("ASIO reopen rejects nonfinite observed rate",
            !original.matches(rate,48000,64,2048,512,-1,27,27));
    check("ASIO reopen rejects changed minimum buffer size",
        !original.matches(48000,48000,128,2048,512,-1,27,27));
    check("ASIO reopen rejects changed maximum buffer size",
        !original.matches(48000,48000,64,4096,512,-1,27,27));
    check("ASIO reopen rejects changed preferred buffer size",
        !original.matches(48000,48000,64,2048,256,-1,27,27));
    check("ASIO reopen rejects changed buffer granularity",
        !original.matches(48000,48000,64,2048,512,0,27,27));
    check("ASIO reopen rejects same-depth native byte-order change",
        !original.matches(48000,48000,64,2048,512,-1,11,11));
    check("ASIO reopen rejects native justification or valid-depth change",
        !original.matches(48000,48000,64,2048,512,-1,18,18));
    check("ASIO reopen rejects integer to floating native type change",
        !original.matches(48000,48000,64,2048,512,-1,19,19));
    check("ASIO reopen rejects native mismatch on either selected channel",
        !original.matches(48000,48000,64,2048,512,-1,27,11)
        &&!original.matches(48000,48000,64,2048,512,-1,11,27));
    const auto rejects = [&](aura::AsioReopenGuard guard)
    {
        return !guard.valid()&&!guard.matches(48000,48000,guard.minFrames,
            guard.maxFrames,guard.preferredFrames,guard.granularity,guard.nativeType,guard.nativeType);
    };
    auto malformed=original;malformed.enabled=false;
    check("disabled ASIO reopen guard never admits an observation",rejects(malformed));
    check("empty ASIO reopen guard never admits an observation",rejects({}));
    malformed=original;malformed.minFrames=0;
    check("ASIO reopen rejects zero minimum geometry",rejects(malformed));
    malformed=original;malformed.maxFrames=32;
    check("ASIO reopen rejects reversed buffer range",rejects(malformed));
    malformed=original;malformed.preferredFrames=32;
    check("ASIO reopen rejects preferred buffer below range",rejects(malformed));
    malformed=original;malformed.preferredFrames=4096;
    check("ASIO reopen rejects preferred buffer above range",rejects(malformed));
    malformed=original;malformed.granularity=-2;
    check("ASIO reopen rejects invalid negative granularity",rejects(malformed));
    for(const int native : {-1,5,32})
    {
        malformed=original;malformed.nativeType=native;
        check("ASIO reopen rejects unknown reserved or DSD native code",rejects(malformed));
    }
    // The adapter calls the same predicate on both observations. These cases
    // exercise its second-use rejection, not createBuffers or native startup.
    const bool before=original.matches(48000,48000,64,2048,512,-1,27,27);
    check("ASIO post-buffer policy accepts an unchanged observation",before
        &&original.matches(48000,48000,64,2048,512,-1,27,27));
    check("ASIO post-buffer policy rejects a late rate change",before
        &&!original.matches(96000,48000,64,2048,512,-1,27,27));
    check("ASIO post-buffer policy rejects a late geometry change",before
        &&!original.matches(48000,48000,64,2048,1024,-1,27,27));
    check("ASIO post-buffer policy rejects a late native pair change",before
        &&!original.matches(48000,48000,64,2048,512,-1,27,19));
}
void reopenRatePolicy()
{
    const auto exercise = [](const std::string& name, double requested, bool guarded,
        std::array<double,2> observations, int failedRead, bool setterSucceeds,
        bool expected, unsigned expectedReads, unsigned expectedSets)
    {
        unsigned reads=0,sets=0;double observed=0;
        const bool accepted=aura::establishAsioRate(requested,guarded,observed,
            [&](double& value)
            {
                const auto index=reads++;
                if(index>=observations.size()||int(index)==failedRead) return false;
                value=observations[index];return true;
            },
            [&](double value)
            {
                ++sets;
                check(name+" setter receives the exact explicit request",value==requested);
                return setterSucceeds;
            });
        check(name,accepted==expected&&reads==expectedReads&&sets==expectedSets);
    };
    exercise("guarded ASIO unchanged rate succeeds without setter",48000,true,{48000,48000},-1,true,true,2,0);
    exercise("guarded ASIO mismatched rate rejects without setter",48000,true,{44100,48000},-1,true,false,1,0);
    exercise("guarded ASIO first read failure rejects without setter",48000,true,{48000,48000},0,true,false,1,0);
    exercise("guarded ASIO readback failure rejects without setter",48000,true,{48000,48000},1,true,false,2,0);
    exercise("guarded ASIO late read change rejects without setter",48000,true,{48000,44100},-1,true,false,2,0);
    exercise("guarded ASIO nonfinite first read rejects without setter",48000,true,
        {std::numeric_limits<double>::quiet_NaN(),48000},-1,true,false,1,0);
    exercise("guarded ASIO nonfinite readback rejects without setter",48000,true,
        {48000,std::numeric_limits<double>::infinity()},-1,true,false,2,0);
    exercise("guarded ASIO invalid request rejects before driver reads",0,true,{48000,48000},-1,true,false,0,0);
    exercise("guarded ASIO infinite request rejects before driver reads",std::numeric_limits<double>::infinity(),
        true,{48000,48000},-1,true,false,0,0);
    exercise("explicit ASIO changed rate sets once and verifies readback",48000,false,{44100,48000},-1,true,true,2,1);
    exercise("explicit ASIO matching rate still avoids setter",48000,false,{48000,48000},-1,true,true,2,0);
    exercise("explicit ASIO setter failure stops before readback",48000,false,{44100,48000},-1,false,false,1,1);
    exercise("explicit ASIO rejects wrong readback after successful setter",48000,false,{44100,44100},-1,true,false,2,1);
    exercise("explicit ASIO rejects readback failure after successful setter",48000,false,{44100,48000},1,true,false,2,1);
    exercise("explicit ASIO read failure never invokes setter",48000,false,{44100,48000},0,true,false,1,0);
}
}
int main()
{
    integerVectors();floatingVectors();invalidCalls();ditherProperties();
    reopenGuardPolicy();reopenRatePolicy();
    std::cout<<"{\"checks\":"<<checks<<",\"failed\":"<<failures
        <<",\"claimLimit\":\"Portable offline encoding and production reopen setup-policy predicates only; no ASIO driver, COM lifecycle, reset recovery, callback timing, hardware or acoustic claim.\"}\n";
    return failures?1:0;
}
