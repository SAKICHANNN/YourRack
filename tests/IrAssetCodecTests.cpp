#include "audio/IrAssetCodec.h"
#include "audio/IrResampler.h"
#include "audio/SampleRates.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>

namespace injection { thread_local int failAfter=-1; thread_local size_t calls=0; }
void* operator new(size_t n) {
    ++injection::calls;
    if(injection::failAfter>=0 && injection::failAfter--==0) throw std::bad_alloc();
    if(auto* p=std::malloc(std::max(size_t(1),n)))return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n){return ::operator new(n);}
void operator delete(void* p)noexcept{std::free(p);}
void operator delete[](void* p)noexcept{std::free(p);}
void operator delete(void* p,size_t)noexcept{std::free(p);}
void operator delete[](void* p,size_t)noexcept{std::free(p);}

namespace {
using Bytes=std::vector<uint8_t>;
using Asset=aura::IrAsset;
using Codec=aura::IrAssetCodec;
int checks=0,failed=0; size_t vectors=0,mutations=0,allocationPoints=0;
void check(const std::string& label,bool pass){++checks;if(!pass){++failed;std::cerr<<label<<" FAILED\n";}}
Bytes hex(const std::string& s){Bytes b;for(size_t i=0;i<s.size();i+=2)b.push_back(uint8_t(std::stoul(s.substr(i,2),nullptr,16)));return b;}
Bytes golden(){return hex("4149523180bb0000030000000000803f0000803e00000000000000800000003f00000000000080be000000000000003e0000000000000000000000bf860eb38230190b0304fb4b1ef0cd51e13a561af95ec270446bd00e2a867e7bfb000000000000000000000000b40043503a0d663f0f161f6ad51f6bb98a193439dc97953452880f86fe153dbd");}
Asset fixed(){Asset a;a.sourceRate=48000;a.matrix={{{1,.25f,0},{-0.f,.5f,0},{-.25f,0,.125f},{0,0,-.5f}}};return a;}
Asset sentinel(){Asset a;a.sourceRate=44100;a.metadata={"old title","old source","old license"};for(size_t p=0;p<4;++p)a.matrix[p]={float(-.75+.1*p),float(.125+.2*p)};return a;}
bool equal(const Asset& a,const Asset& b){
    if(a.sourceRate!=b.sourceRate || a.metadata.title!=b.metadata.title || a.metadata.provenance!=b.metadata.provenance || a.metadata.license!=b.metadata.license)return false;
    for(size_t p=0;p<4;++p){if(a.matrix[p].size()!=b.matrix[p].size())return false;
        for(size_t i=0;i<a.matrix[p].size();++i)if(std::bit_cast<uint32_t>(a.matrix[p][i])!=std::bit_cast<uint32_t>(b.matrix[p][i]))return false;}
    return true;
}
void put(Bytes& b,uint32_t v,unsigned n=4){for(unsigned i=0;i<n;++i)b.push_back(uint8_t(v>>(i*8)));}
void tag(Bytes& b,const char* s){for(unsigned i=0;i<4;++i)b.push_back(uint8_t(s[i]));}
void chunk(Bytes& b,const char* s,const Bytes& x){tag(b,s);put(b,uint32_t(x.size()));b.insert(b.end(),x.begin(),x.end());if(x.size()%2)b.push_back(0);}
Bytes wav(const Asset& a,const std::vector<size_t>& paths,bool fact=true){
    Bytes fmt;put(fmt,3,2);put(fmt,uint32_t(paths.size()),2);put(fmt,a.sourceRate);put(fmt,a.sourceRate*uint32_t(paths.size())*4);put(fmt,uint32_t(paths.size())*4,2);put(fmt,32,2);
    Bytes data;for(size_t i=0;i<a.matrix[0].size();++i)for(size_t p:paths)put(data,std::bit_cast<uint32_t>(a.matrix[p][i]));
    Bytes body;tag(body,"WAVE");chunk(body,"fmt ",fmt);if(fact){Bytes count;put(count,uint32_t(a.matrix[0].size()));chunk(body,"fact",count);}chunk(body,"data",data);
    Bytes out;tag(out,"RIFF");put(out,uint32_t(body.size()));out.insert(out.end(),body.begin(),body.end());return out;
}
Bytes read(const std::string& path){std::ifstream f(path,std::ios::binary);if(!f)throw std::runtime_error("fixture open");return Bytes(std::istreambuf_iterator<char>(f),{});}
struct Reader {
    const Bytes& b;size_t at=0;
    uint32_t u32(){if(b.size()-at<4)throw std::runtime_error("fixture u32");uint32_t v=0;for(unsigned j=0;j<4;++j)v|=uint32_t(b[at++])<<(8*j);return v;}
    Bytes take(size_t n){if(n>b.size()-at)throw std::runtime_error("fixture blob");Bytes x(b.begin()+std::ptrdiff_t(at),b.begin()+std::ptrdiff_t(at+n));at+=n;return x;}
};
std::string str(const Bytes& b){return std::string(b.begin(),b.end());}
void external(const std::string& path){
    auto all=read(path);Reader r{all};check("fixture magic",r.take(4)==Bytes({'I','A','T','1'}));const auto count=r.u32();
    for(uint32_t i=0;i<count;++i){const auto kind=r.u32();std::array<uint32_t,6> sizes{};for(auto& n:sizes)n=r.u32();std::array<Bytes,6> blobs;for(size_t j=0;j<6;++j)blobs[j]=r.take(sizes[j]);
        Asset a=sentinel(),old=a;std::string error;const Asset::Metadata meta{str(blobs[3]),str(blobs[4]),str(blobs[5])};bool ok=false;
        if(kind<=1)ok=Codec::importMatrixWav(blobs[0],meta,a,error);
        else if(kind<=3)ok=Codec::importStereoPair(blobs[0],blobs[1],meta,a,error);
        else if(kind==4 || kind==5)ok=Codec::decode(blobs[0],a,error);
        else throw std::runtime_error("fixture kind");
        const bool expected=kind==0 || kind==2 || kind==5;check("vector "+std::to_string(i),ok==expected && (ok?error.empty():!error.empty()&&equal(a,old)));
        if(ok){Bytes wire;Asset fresh;check("vector golden "+std::to_string(i),Codec::encode(a,wire,error)&&wire==blobs[2]);check("vector fresh "+std::to_string(i),Codec::decode(wire,fresh,error)&&equal(a,fresh));}
        ++vectors;
    }
    check("fixture exact consumption",r.at==all.size());
}
template<class F,class R>void inject(const std::string& name,F invoke,R reset){
    reset();
    size_t begin=injection::calls;const bool baseline=invoke(false);const size_t count=injection::calls-begin;check(name+" baseline",baseline);
    for(size_t point=0;point<count;++point){reset();injection::failAfter=int(point);bool pass=false;
        try{pass=invoke(true);}catch(...){injection::failAfter=-1;check(name+" exception escaped",false);continue;}
        injection::failAfter=-1;check(name+" allocation "+std::to_string(point),pass);++allocationPoints;
    }
    reset();check(name+" recovery",invoke(false));
}
// WAV samples are authored as little-endian bytes, independently of IrAsset or
// the production encoder. Reduced precision is left-aligned in its container.
Bytes rawWav(uint16_t channels,uint16_t bits,bool floating,const Bytes& data,
             uint32_t rate=48000,uint16_t validBits=0,uint32_t mask=0){
    Bytes fmt;put(fmt,validBits?0xfffe:floating?3:1,2);put(fmt,channels,2);put(fmt,rate);
    put(fmt,rate*channels*(bits/8));put(fmt,channels*(bits/8),2);put(fmt,bits,2);
    if(validBits){put(fmt,22,2);put(fmt,validBits,2);put(fmt,mask);
        put(fmt,floating?3:1);put(fmt,0,2);put(fmt,0x10,2);
        const auto tail=hex("800000aa00389b71");fmt.insert(fmt.end(),tail.begin(),tail.end());}
    Bytes body;tag(body,"WAVE");chunk(body,"fmt ",fmt);chunk(body,"data",data);
    Bytes out;tag(out,"RIFF");put(out,uint32_t(body.size()));out.insert(out.end(),body.begin(),body.end());return out;
}
Asset independentExpected(std::vector<float> ll,std::vector<float> rr,const Asset::Metadata& meta={},uint32_t rate=48000){
    Asset a;a.sourceRate=rate;a.metadata=meta;a.matrix[1].resize(ll.size());a.matrix[2].resize(ll.size());
    a.matrix[0]=std::move(ll);a.matrix[3]=std::move(rr);return a;
}
void independent(){
    // Literal RIFF containers: mono [-0, 2, -1.5, +0]; stereo frames
    // [(-0, 2), (.25, -0), (-1.5, +0)]. Keep edges and out-of-unit values.
    const auto mono=hex("524946463400000057415645666d7420100000000300010080bb000000ee020004002000646174611000000000000080000000400000c0bf00000000");
    const auto stereo=hex("524946463c00000057415645666d7420100000000300020080bb000000dc050008002000646174611800000000000080000000400000803e000000800000c0bf00000000");
    const Asset::Metadata meta{"independent IR","literal WAV bytes","test only"};
    const auto expectedMono=independentExpected({-0.f,2.f,-1.5f,0.f},{-0.f,2.f,-1.5f,0.f},meta);
    const auto expectedStereo=independentExpected({-0.f,.25f,-1.5f},{2.f,-0.f,0.f},meta);
    Asset output=sentinel();std::string error="stale";
    check("independent literal mono exact bits",Codec::importIndependentWav(mono,meta,output,error)&&error.empty()&&equal(output,expectedMono));
    Bytes wire;Asset restored;check("independent mono AIR exact roundtrip",Codec::encode(output,wire,error)&&Codec::decode(wire,restored,error)&&equal(restored,expectedMono));
    const auto canonical=hex("4149523180bb00000400000000000080000000400000c0bf00000000000000000000000000000000000000000000000000000000000000000000000000000080000000400000c0bf00000000");
    check("independent mono AIR1 canonical prefix unchanged",wire.size()>=canonical.size()&&std::equal(canonical.begin(),canonical.end(),wire.begin()));
    Bytes again;check("independent mono AIR fresh exact reencode",Codec::encode(restored,again,error)&&again==wire);
    error="stale";check("independent literal stereo exact mapping",Codec::importIndependentWav(stereo,meta,output,error)&&error.empty()&&equal(output,expectedStereo));
    check("independent stereo AIR exact roundtrip",Codec::encode(output,wire,error)&&Codec::decode(wire,restored,error)&&equal(restored,expectedStereo));
    check("independent stereo AIR fresh exact reencode",Codec::encode(restored,again,error)&&again==wire);
    const auto pcm16=rawWav(1,16,false,hex("00800040ff7f0000"));
    check("independent PCM16 mono extrema",Codec::importIndependentWav(pcm16,{},output,error)&&equal(output,independentExpected({-1.f,.5f,32767.f/32768.f,0.f},{-1.f,.5f,32767.f/32768.f,0.f})));
    const auto pcm24=rawWav(2,24,false,hex("000080ffff7f0000400000c0000000000000"));
    check("independent PCM24 stereo mapping",Codec::importIndependentWav(pcm24,{},output,error)&&equal(output,independentExpected({-1.f,.5f,0.f},{8388607.f/8388608.f,-.5f,0.f})));
    const auto pcm32=rawWav(1,32,false,hex("00000080ffffff7f00000040"));
    check("independent PCM32 binary32 rounding",Codec::importIndependentWav(pcm32,{},output,error)&&equal(output,independentExpected({-1.f,1.f,.5f},{-1.f,1.f,.5f})));
    const auto reduced=rawWav(2,24,false,hex("000080f0ff7f"),48000,20,3);
    check("independent extensible reduced precision",Codec::importIndependentWav(reduced,{},output,error)&&equal(output,independentExpected({-1.f},{524287.f/524288.f})));
    const auto floatExt=rawWav(2,32,true,hex("0000008000000040"),48000,32,3);
    check("independent extensible float signed zero",Codec::importIndependentWav(floatExt,{},output,error)&&equal(output,independentExpected({-0.f},{2.f})));
    for(uint32_t rate:aura::audioSampleRates){
        const auto input=rawWav(1,32,true,hex("0000008000000040"),rate);
        check("independent nominal rate "+std::to_string(rate),Codec::importIndependentWav(input,{},output,error)&&equal(output,independentExpected({-0.f,2.f},{-0.f,2.f},{},rate)));
    }
    const auto previous=sentinel();
    auto reject=[&](const std::string& label,const Bytes& input,const Asset::Metadata& metadata=Asset::Metadata{}){
        output=previous;error="stale";check(label,!Codec::importIndependentWav(input,metadata,output,error)&&!error.empty()&&error!="stale"&&equal(output,previous));};
    reject("independent rejects valid four channel WAV",wav(fixed(),{0,1,2,3}));
    reject("independent rejects valid three channel WAV",rawWav(3,32,true,hex("000000000000000000000000")));
    reject("independent rejects zero channels",rawWav(0,32,true,{}));
    auto broken=mono;broken.pop_back();reject("independent malformed RIFF atomic",broken);
    broken=mono;broken[40]=15;reject("independent partial frame atomic",broken);
    broken=mono;broken[44]=0;broken[45]=0;broken[46]=0x80;broken[47]=0x7f;reject("independent mono infinity atomic",broken);
    broken=stereo;broken[64]=1;broken[65]=0;broken[66]=0xc0;broken[67]=0x7f;reject("independent late right NaN atomic",broken);
    broken=mono;chunk(broken,"data",hex("00000000"));const auto riffSize=uint32_t(broken.size()-8);
    for(unsigned byte=0;byte<4;++byte)broken[4+byte]=uint8_t(riffSize>>(byte*8));
    reject("independent late duplicate data atomic",broken);
    reject("independent unsupported rate atomic",rawWav(1,32,true,hex("00000000"),12345));
    reject("independent unsupported PCM8 atomic",rawWav(1,8,false,hex("80")));
    reject("independent nonzero reduced precision padding atomic",rawWav(1,24,false,hex("010080"),48000,20));
    reject("independent speaker mask mismatch atomic",rawWav(2,32,true,hex("0000000000000000"),48000,32,1));
    reject("independent empty data atomic",rawWav(1,32,true,{}));
    reject("independent metadata invalid atomic",mono,{std::string("a\0b",3),"",""});
    reject("independent metadata cap atomic",mono,{std::string(Codec::maxMetadataBytes+1,'a'),"",""});
    reject("independent container byte cap atomic",Bytes(Codec::maxBytes+1));
    Bytes maximumData(aura::MatrixConvolver::maxIrSamples*4);maximumData[maximumData.size()-1]=0x80;
    const auto maximum=rawWav(1,32,true,maximumData,192000);
    check("independent maximum length remains exact",Codec::importIndependentWav(maximum,{},output,error)&&output.sourceRate==192000&&output.matrix[0].size()==aura::MatrixConvolver::maxIrSamples&&output.matrix[3].size()==aura::MatrixConvolver::maxIrSamples&&std::bit_cast<uint32_t>(output.matrix[0].back())==0x80000000u&&std::bit_cast<uint32_t>(output.matrix[3].back())==0x80000000u);
    maximumData.resize(maximumData.size()+4);reject("independent sample length cap atomic",rawWav(1,32,true,maximumData,192000));
    const Asset::Metadata longMeta{std::string(80,'a'),std::string(90,'b'),std::string(100,'c')};
    const auto longMono=independentExpected(expectedMono.matrix[0],expectedMono.matrix[3],longMeta);
    const auto longStereo=independentExpected(expectedStereo.matrix[0],expectedStereo.matrix[3],longMeta);
    inject("independent mono",[&](bool fail){const bool ok=Codec::importIndependentWav(mono,longMeta,output,error);return fail?!ok&&error=="IR allocation"&&equal(output,previous):ok&&equal(output,longMono);},[&]{output=previous;});
    inject("independent stereo",[&](bool fail){const bool ok=Codec::importIndependentWav(stereo,longMeta,output,error);return fail?!ok&&error=="IR allocation"&&equal(output,previous):ok&&equal(output,longStereo);},[&]{output=previous;});
    auto aliased=previous;aliased.metadata=longMeta;
    inject("independent metadata alias",[&](bool fail){const bool ok=Codec::importIndependentWav(mono,output.metadata,output,error);return fail?!ok&&error=="IR allocation"&&equal(output,aliased):ok&&equal(output,longMono);},[&]{output=aliased;});
}
void independentPair(){
    // Separately exported mono corrections: distinct level, leading/tail zeros
    // and signed-zero samples must survive import and embedded-state reload.
    const auto left=rawWav(1,32,true,hex("00000080000000400000c0bf00000000"));
    const auto right=rawWav(1,32,true,hex("000000000000003f0000008000004040"));
    const Asset::Metadata meta{"two mono corrections","left.wav | right.wav","test only"};
    const auto expected=independentExpected({-0.f,2.f,-1.5f,0.f},{0.f,.5f,-0.f,3.f},meta);
    Asset output=sentinel();std::string error="stale";
    check("independent pair literal float exact LL/RR bits",Codec::importIndependentPair(left,right,meta,output,error)&&error.empty()&&equal(output,expected));
    check("independent pair crosspaths remain positive zero",std::all_of(output.matrix[1].begin(),output.matrix[1].end(),[](float x){return std::bit_cast<uint32_t>(x)==0;})&&std::all_of(output.matrix[2].begin(),output.matrix[2].end(),[](float x){return std::bit_cast<uint32_t>(x)==0;}));
    Bytes wire,again;Asset restored;
    check("independent pair AIR exact roundtrip",Codec::encode(output,wire,error)&&Codec::decode(wire,restored,error)&&equal(restored,expected));
    const auto canonical=hex("4149523180bb000004000000"
                             "00000080000000400000c0bf00000000"
                             "00000000000000000000000000000000"
                             "00000000000000000000000000000000"
                             "000000000000003f0000008000004040");
    check("independent pair AIR1 LL/LR/RL/RR canonical prefix",wire.size()>=canonical.size()&&std::equal(canonical.begin(),canonical.end(),wire.begin()));
    check("independent pair AIR fresh exact reencode",Codec::encode(restored,again,error)&&again==wire);
    const auto pcmLeft=rawWav(1,16,false,hex("00800040ff7f0000"));
    check("independent pair permits different PCM and float encodings",Codec::importIndependentPair(pcmLeft,right,{},output,error)&&equal(output,independentExpected({-1.f,.5f,32767.f/32768.f,0.f},{0.f,.5f,-0.f,3.f})));
    for(uint32_t rate:aura::audioSampleRates){
        const auto l=rawWav(1,32,true,hex("0000008000000040"),rate),r=rawWav(1,32,true,hex("0000003f00000080"),rate);
        check("independent pair original nominal rate "+std::to_string(rate),Codec::importIndependentPair(l,r,{},output,error)&&equal(output,independentExpected({-0.f,2.f},{.5f,-0.f},{},rate)));
    }
    const auto previous=sentinel();
    auto reject=[&](const std::string& label,const Bytes& l,const Bytes& r,const Asset::Metadata& metadata=Asset::Metadata{}){
        output=previous;error="stale";check(label,!Codec::importIndependentPair(l,r,metadata,output,error)&&!error.empty()&&error!="stale"&&equal(output,previous));};
    reject("independent pair unequal source rates atomic",left,rawWav(1,32,true,hex("000000000000003f0000008000004040"),44100));
    reject("independent pair unequal original lengths atomic",left,rawWav(1,32,true,hex("00000000")));
    const auto stereo=wav(fixed(),{0,3}),matrix=wav(fixed(),{0,1,2,3});
    reject("independent pair left stereo rejects without mode inference",stereo,right);
    reject("independent pair right stereo rejects without mode inference",left,stereo);
    reject("independent pair left matrix rejects atomically",matrix,right);
    reject("independent pair right matrix rejects atomically",left,matrix);
    reject("independent pair late left nonfinite atomic",rawWav(1,32,true,hex("000000000000003f000000000000807f")),right);
    reject("independent pair late right nonfinite atomic",left,rawWav(1,32,true,hex("000000000000003f000000000100c07f")));
    auto malformed=right;malformed.pop_back();reject("independent pair malformed right atomic",left,malformed);
    reject("independent pair unsupported original rate atomic",left,rawWav(1,32,true,hex("00000000"),12345));
    reject("independent pair empty original data atomic",left,rawWav(1,32,true,{}));
    reject("independent pair metadata validation atomic",left,right,{std::string("a\0b",3),"",""});
    reject("independent pair right byte bound atomic",left,Bytes(Codec::maxBytes+1));
    Bytes maximumData(aura::MatrixConvolver::maxIrSamples*4);maximumData.back()=0x80;
    const auto maximum=rawWav(1,32,true,maximumData,192000);
    check("independent pair maximum original length retained",Codec::importIndependentPair(maximum,maximum,{},output,error)&&output.sourceRate==192000&&output.matrix[0].size()==aura::MatrixConvolver::maxIrSamples&&output.matrix[3].size()==aura::MatrixConvolver::maxIrSamples&&std::bit_cast<uint32_t>(output.matrix[0].back())==0x80000000u&&std::bit_cast<uint32_t>(output.matrix[3].back())==0x80000000u);
    maximumData.resize(maximumData.size()+4);reject("independent pair original sample cap atomic",maximum,rawWav(1,32,true,maximumData,192000));
    const Asset::Metadata longMeta{std::string(80,'a'),std::string(90,'b'),std::string(100,'c')};
    auto longExpected=expected;longExpected.metadata=longMeta;
    inject("independent pair",[&](bool fail){const bool ok=Codec::importIndependentPair(left,right,longMeta,output,error);return fail?!ok&&error=="IR allocation"&&equal(output,previous):ok&&equal(output,longExpected);},[&]{output=previous;});
    auto aliased=previous;aliased.metadata=longMeta;
    inject("independent pair metadata alias",[&](bool fail){const bool ok=Codec::importIndependentPair(left,right,output.metadata,output,error);return fail?!ok&&error=="IR allocation"&&equal(output,aliased):ok&&equal(output,longExpected);},[&]{output=aliased;});
    check("existing stereo-matrix pair still rejects two mono files",!Codec::importStereoPair(left,right,{},output,error)&&error=="WAV channels"&&equal(output,longExpected));
}
void defaults(){
    auto a=fixed();auto g=golden();std::string error;Bytes wire;Asset decoded;
    check("independent hashlib golden",Codec::encode(a,wire,error)&&error.empty()&&wire==g);
    check("fresh exact bits",Codec::decode(g,decoded,error)&&equal(a,decoded));
    auto w=wav(a,{0,1,2,3}),left=wav(a,{0,2}),right=wav(a,{1,3});
    check("float fmt16 compatibility",Codec::importMatrixWav(w,a.metadata,decoded,error)&&equal(a,decoded));
    check("missing fact compatibility",Codec::importMatrixWav(wav(a,{0,1,2,3},false),a.metadata,decoded,error)&&equal(a,decoded));
    check("explicit speaker input stereo pair",Codec::importStereoPair(left,right,a.metadata,decoded,error)&&equal(a,decoded));
    Codec::Digest id{},other{};check("canonical content digest",Codec::identity(a,id,error)&&Bytes(id.begin(),id.end())==hex("860eb38230190b0304fb4b1ef0cd51e13a561af95ec270446bd00e2a867e7bfb"));
    decoded.metadata={"different title","source moved","license changed"};check("metadata excluded identity",Codec::identity(decoded,other,error)&&id==other);
    decoded.matrix[1][0]=0;check("negative zero is content",Codec::identity(decoded,other,error)&&id!=other);
    decoded=a;decoded.sourceRate=44100;check("source rate is content",Codec::identity(decoded,other,error)&&id!=other);
    for(uint32_t rate:aura::audioSampleRates){
        auto original=a;original.sourceRate=rate;original.metadata={"nominal rate asset","original source","test only"};
        const auto label=std::to_string(rate);Bytes state;Asset restored;
        check("AIR exact source rate and float bits "+label,Codec::encode(original,state,error)&&Codec::decode(state,restored,error)&&equal(original,restored));
        bool header=state.size()>=8;for(unsigned byte=0;byte<4&&header;++byte)header&=state[4+byte]==uint8_t(rate>>(8*byte));
        check("AIR canonical little endian source rate "+label,header);
        Bytes again;check("AIR fresh exact reencode "+label,Codec::encode(restored,again,error)&&again==state);
        check("WAV matrix nominal source rate "+label,Codec::importMatrixWav(wav(original,{0,1,2,3}),original.metadata,restored,error)&&equal(original,restored));
        check("WAV stereo pair nominal source rate "+label,Codec::importStereoPair(wav(original,{0,2}),wav(original,{1,3}),original.metadata,restored,error)&&equal(original,restored));
        check("nominal rate remains content identity "+label,Codec::identity(original,other,error)&&(rate==a.sourceRate?other==id:other!=id));
    }
    for(uint32_t rate:{12345u,768000u}){
        auto unsupported=a;unsupported.sourceRate=rate;const auto label=std::to_string(rate);Asset output=a;
        check("unsupported WAV matrix rate rejects atomically "+label,!Codec::importMatrixWav(wav(unsupported,{0,1,2,3}),{},output,error)&&!error.empty()&&equal(output,a));
        check("unsupported WAV stereo pair rate rejects atomically "+label,!Codec::importStereoPair(wav(unsupported,{0,2}),wav(unsupported,{1,3}),{},output,error)&&!error.empty()&&equal(output,a));
        auto unsupportedState=g;for(unsigned byte=0;byte<4;++byte)unsupportedState[4+byte]=uint8_t(rate>>(8*byte));
        check("unsupported AIR rate rejects atomically "+label,!Codec::decode(unsupportedState,output,error)&&!error.empty()&&equal(output,a));
        Bytes rejected={1,2,3};check("unsupported authored rate rejects fresh "+label,!Codec::encode(unsupported,rejected,error)&&!error.empty()&&rejected.empty());
    }
    auto maximum=a;maximum.sourceRate=192000;for(auto& path:maximum.matrix)path.resize(aura::MatrixConvolver::maxIrSamples);
    Bytes maximumState;Asset maximumRestored;
    check("high rate maximum length AIR exact roundtrip",Codec::encode(maximum,maximumState,error)&&Codec::decode(maximumState,maximumRestored,error)&&equal(maximum,maximumRestored));
    for(auto& path:maximum.matrix)path.push_back(0.f);
    check("high rate length cap unchanged",!Codec::encode(maximum,maximumState,error)&&!error.empty()&&maximumState.empty());
    a.metadata={std::string(80,'a'),std::string(90,'b'),std::string(100,'c')};auto wa=wav(a,{0,1,2,3});auto la=wav(a,{0,2}),ra=wav(a,{1,3});Bytes ga;check("long metadata encode",Codec::encode(a,ga,error));
    // Set up output before enabling fault injection. Invocation itself performs only product calls.
    const auto previous=sentinel();Asset output=previous;Bytes encoded;Codec::Digest digest{};
    auto resetOutput=[&]{output=previous;};
    inject("import matrix",[&](bool fail){bool ok=Codec::importMatrixWav(wa,a.metadata,output,error);return fail?!ok&&!error.empty()&&equal(output,previous):ok&&equal(output,a);},resetOutput);
    inject("import pair",[&](bool fail){bool ok=Codec::importStereoPair(la,ra,a.metadata,output,error);return fail?!ok&&!error.empty()&&equal(output,previous):ok&&equal(output,a);},resetOutput);
    inject("decode",[&](bool fail){bool ok=Codec::decode(ga,output,error);return fail?!ok&&!error.empty()&&equal(output,previous):ok&&equal(output,a);},resetOutput);
    inject("encode",[&](bool fail){bool ok=Codec::encode(a,encoded,error);return fail?!ok&&!error.empty()&&encoded.empty():ok&&encoded==ga;},[&]{encoded={1,2,3};});
    const auto before=injection::calls;const bool identified=Codec::identity(a,digest,error);const bool noAlloc=before==injection::calls;check("identity valid",identified);check("identity no allocations",noAlloc);
    // Metadata references may be the output's own fields.
    check("metadata alias import",Codec::importMatrixWav(wa,output.metadata,output,error)&&equal(output,a));
    for(const auto& invalid:std::vector<std::string>{std::string(4097,'a'),std::string("a\0b",3),std::string("\xc0\xaf",2),std::string("\xed\xa0\x80",3),std::string("\xf4\x90\x80\x80",4)}){
        auto bad=a;bad.metadata.title=invalid;encoded={1,2,3};check("invalid metadata fresh encode",!Codec::encode(bad,encoded,error)&&encoded.empty()&&!error.empty());
        check("invalid metadata atomic import",!Codec::importMatrixWav(wa,bad.metadata,output,error)&&equal(output,a));
        check("invalid metadata outside identity",Codec::identity(bad,other,error)&&other==id&&error.empty());
    }
    auto bad=a;bad.matrix[0][0]=std::numeric_limits<float>::infinity();digest.fill(255);
    check("invalid identity clears digest",!Codec::identity(bad,digest,error)&&std::all_of(digest.begin(),digest.end(),[](auto v){return v==0;}));
    for(unsigned scenario=0;scenario<5;++scenario){bad=a;
        if(scenario==0)bad.sourceRate=768000;
        if(scenario==1)bad.matrix[0].clear();
        if(scenario==2)bad.matrix[1].pop_back();
        if(scenario==3)for(auto& p:bad.matrix)p.resize(131073);
        if(scenario==4)bad.matrix[3][1]=std::numeric_limits<float>::quiet_NaN();
        encoded={1,2,3};check("invalid content fresh encode",!Codec::encode(bad,encoded,error)&&encoded.empty()&&!error.empty());
    }
    uint32_t rng=0x15a40913;
    for(size_t i=0;i<2400;++i){auto bytes=i%2?g:w; rng=rng*1664525+1013904223;const size_t pos=rng%bytes.size();rng=rng*1664525+1013904223;bytes[pos]^=uint8_t(1+(rng%255));
        Asset value=previous;bool ok=i%2?Codec::decode(bytes,value,error):Codec::importMatrixWav(bytes,{},value,error);
        if(ok){Bytes state;Asset again;check("mutation accepted invariant",Codec::encode(value,state,error)&&Codec::decode(state,again,error)&&equal(value,again));}
        else check("mutation atomic rejection",!error.empty()&&equal(value,previous));
        ++mutations;
    }
}
bool render(const std::string& path){
    const auto bytes=read(path);Asset a;std::string error;aura::IrResampler::Result converted;
    if(!Codec::decode(bytes,a,error)||!aura::IrResampler::convert(a.matrix,a.sourceRate,a.sourceRate,converted,error))return false;
    aura::MatrixConvolver core;if(!core.prepare(converted.matrix))return false;
    const size_t n=a.matrix[0].size()+aura::MatrixConvolver::latencySamples+37;
    std::vector<float> l(n),r(n),yl(n),yr(n);l[0]=1;r[7]=.5f;core.process(l.data(),r.data(),yl.data(),yr.data(),n);double worst=0;
    for(size_t j=0;j<n;++j){double el=0,er=0;const auto d=aura::MatrixConvolver::latencySamples;
        if(!std::isfinite(yl[j])||!std::isfinite(yr[j]))return false;
        if(j>=d&&j-d<a.matrix[0].size()){el=a.matrix[0][j-d];er=a.matrix[2][j-d];}
        if(j>=d+7&&j-d-7<a.matrix[0].size()){el+=.5*a.matrix[1][j-d-7];er+=.5*a.matrix[3][j-d-7];}
        worst=std::max({worst,std::abs(double(yl[j])-el),std::abs(double(yr[j])-er)});}
    std::cout<<"{\"freshProcessRender\":true,\"sourceRate\":"<<a.sourceRate<<",\"samples\":"<<a.matrix[0].size()<<",\"worstError\":"<<worst<<"}\n";return worst<=1e-6;
}
}
int main(int argc,char** argv){try{
    if(argc==3&&std::string(argv[1])=="--render-state")return render(argv[2])?0:1;
    defaults();independent();independentPair();if(argc==2)external(argv[1]);
    std::cout<<"{\"checks\":"<<checks<<",\"failed\":"<<failed<<",\"externalVectors\":"<<vectors<<",\"mutations\":"<<mutations<<",\"allocationPoints\":"<<allocationPoints<<"}\n";return failed?1:0;
}catch(const std::exception& e){injection::failAfter=-1;std::cerr<<e.what()<<'\n';return 2;}}
