#include "audio/IrResampler.h"
#include "audio/SampleRates.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <new>
#include <numbers>
#include <numeric>
#include <string>

// Offline resource-failure injection. This is not a callback allocator test.
namespace injection {thread_local int failAfter=-1;thread_local size_t calls=0;}
void* operator new(size_t n)
{
    ++injection::calls;
    if(injection::failAfter>=0 && injection::failAfter--==0)throw std::bad_alloc();
    if(auto* p=std::malloc(std::max(size_t(1),n)))return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n){return ::operator new(n);}
void operator delete(void* p)noexcept{std::free(p);}
void operator delete[](void* p)noexcept{std::free(p);}
void operator delete(void* p,size_t)noexcept{std::free(p);}
void operator delete[](void* p,size_t)noexcept{std::free(p);}

namespace
{
using Matrix=aura::MatrixConvolver::Matrix;
using Result=aura::IrResampler::Result;
using Complex=std::complex<double>;
constexpr double pi=std::numbers::pi_v<double>;
int checks=0,failed=0,phases=0;
bool first=true;
double worstComplex=0,worstDc=0,worstTiming=0,worstImage=-600,worstFold=-600;
void check(const char* name,bool passed,double value=0,double limit=0)
{
    if(!first)std::cout<<",\n";
    first=false;++checks;failed+=!passed;
    std::cout<<"{\"name\":\""<<name<<"\",\"passed\":"<<(passed?"true":"false")
             <<",\"value\":"<<value<<",\"limit\":"<<limit<<"}";
}
Matrix make(size_t n){Matrix h;for(auto& p:h)p.resize(n);return h;}
bool convert(const Matrix& h,uint32_t src,uint32_t dst,Result& result)
{
    std::string error;return aura::IrResampler::convert(h,src,dst,result,error)&&error.empty();
}
// Direct finite DTFT recurrence, independent of product sinc/table/index logic.
Complex response(const std::vector<float>& data,double f,uint32_t rate)
{
    const auto step=std::polar(1.0,-2*pi*f/rate);
    Complex phase{1,0},sum{};
    for(float x:data){sum+=double(x)*phase;phase*=step;}
    return sum;
}
uint32_t expectedDelay(uint32_t src,uint32_t dst)
{
    if(src==dst)return 0;
    const uint64_t p=dst/std::gcd(src,dst),q=src/std::gcd(src,dst);
    const uint64_t radius=(2560*std::max(p,q)+19*p-1)/(19*p);
    return uint32_t((radius*p+q-1)/q);
}
size_t expectedLength(size_t n,uint32_t src,uint32_t dst)
{
    if(src==dst)return n;
    const uint64_t p=dst/std::gcd(src,dst),q=src/std::gcd(src,dst);
    const uint64_t radius=(2560*std::max(p,q)+19*p-1)/(19*p);
    return size_t(expectedDelay(src,dst)+(n-1+radius)*p/q+1);
}
void phaseQualification(uint32_t src,uint32_t dst)
{
    const int q=int(src/std::gcd(src,dst));
    const double gains[]={1,-.5,.25,-.125};
    const double nyquist=double(std::min(src,dst))/2;
    for(int group=0;group<q;group+=4)
    {
        auto h=make(size_t(q));
        for(int path=0;path<4;++path)if(group+path<q)h[size_t(path)][size_t(group+path)]=float(gains[path]);
        Result result;const bool success=convert(h,src,dst,result);
        char label[120];std::snprintf(label,sizeof(label),"metadata %u to %u group%d",src,dst,group);
        check(label,success && result.sampleRate==dst && result.additionalLatencySamples==expectedDelay(src,dst)
              && std::all_of(result.matrix.begin(),result.matrix.end(),[&](auto& v){return v.size()==expectedLength(size_t(q),src,dst);}));
        if(!success)continue;
        for(int path=0;path<4 && group+path<q;++path)
        {
            ++phases;double maxComplex=0,maxDb=0,maxPhase=0;
            for(int point=0;point<132;++point)
            {
                const double f=point<129 ? .9*nyquist*point/128 : point==129 ? 100 : point==130 ? 1000 : 10000;
                const auto observed=response(result.matrix[size_t(path)],f,dst)*std::polar(1.0,2*pi*f*result.additionalLatencySamples/dst);
                const auto expected=gains[path]*std::polar(1.0,-2*pi*f*(group+path)/src);
                const auto ratio=observed/expected;
                maxComplex=std::max(maxComplex,std::abs(ratio-Complex{1,0}));
                maxDb=std::max(maxDb,std::abs(20*std::log10(std::max(1e-300,std::abs(ratio)))));
                maxPhase=std::max(maxPhase,std::abs(std::arg(ratio)));
            }
            double dc=0,moment=0;
            for(size_t j=0;j<result.matrix[size_t(path)].size();++j)
            {double x=result.matrix[size_t(path)][j];dc+=x;moment+=(double(j)-result.additionalLatencySamples)*x;}
            const double dcError=std::abs(dc/gains[path]-1),timing=std::abs(moment/dc-double(group+path)*dst/src);
            worstComplex=std::max(worstComplex,maxComplex);worstDc=std::max(worstDc,dcError);worstTiming=std::max(worstTiming,timing);
            std::snprintf(label,sizeof(label),"phase %u to %u n%d",src,dst,group+path);
            check(label,maxComplex<=1e-5 && maxDb<=.001 && maxPhase<=.001 && dcError<=1e-6 && timing<=1e-3,maxComplex,1e-5);
            if(src<dst)
            {
                const double frequencies[]={src/2.,src/2.+(dst-src)*.1,(src+dst)/4.,.99*dst/2.};
                for(int i=0;i<4;++i)
                {
                    const double db=20*std::log10(std::max(1e-300,std::abs(response(result.matrix[size_t(path)],frequencies[i],dst)/gains[path])));
                    worstImage=std::max(worstImage,db);
                    std::snprintf(label,sizeof(label),"image %u to %u n%d point%d",src,dst,group+path,i);
                    check(label,db<=-100,db,-100);
                }
            }
        }
    }
}
void sparseQualification(uint32_t src,uint32_t dst)
{
    auto h=make(1024);
    for(size_t path=0;path<4;++path){h[path][0]=float(.03*(path+1));h[path][17]=float(-.17*(path+1));h[path][93]=float(.11*(path+1));h[path][1023]=float(.07*(path+1));}
    Result result;const bool success=convert(h,src,dst,result);double maximum=0;
    if(success)for(size_t path=0;path<4;++path)
    {
        double norm=0;for(float x:h[path])norm+=std::abs(double(x));
        for(int k=0;k<=128;++k)
        {
            const double f=.9*std::min(src,dst)/2.*k/128;
            maximum=std::max(maximum,std::abs(response(result.matrix[path],f,dst)*std::polar(1.,2*pi*f*result.additionalLatencySamples/dst)-response(h[path],f,src))/norm);
        }
    }
    char label[100];std::snprintf(label,sizeof(label),"sparse full boundary transfer %u to %u",src,dst);
    check(label,success && maximum<=1e-5,maximum,1e-5);
    h=make(4096);check("zero IR remains zero",convert(h,src,dst,result) && std::all_of(result.matrix.begin(),result.matrix.end(),[](auto& v){return std::all_of(v.begin(),v.end(),[](float x){return x==0;});}));
    if(src>dst)
    {
        h=make(8192);const double f=(src+dst)/4.;double inputEnergy=0;
        for(size_t n=0;n<8192;++n)
        {
            const double x=.5*(1-std::cos(2*pi*n/8191.))*std::cos(2*pi*f*n/src);h[0][n]=float(x);inputEnergy+=x*x;
        }
        const bool ok=convert(h,src,dst,result);double outputEnergy=0;size_t count=0;
        if(ok)
        {
            const size_t start=result.additionalLatencySamples+size_t(1024ull*dst/src);
            const size_t end=result.additionalLatencySamples+size_t(7168ull*dst/src);
            for(size_t n=start;n<end;++n){const double x=result.matrix[0][n];outputEnergy+=x*x;++count;}
        }
        const double ratio=(std::sqrt(outputEnergy/std::max(size_t(1),count)))/(double(src)/dst*std::sqrt(inputEnergy/8192));
        const double db=20*std::log10(std::max(1e-300,ratio));worstFold=std::max(worstFold,db);
        std::snprintf(label,sizeof(label),"downsample Hann stopband %u to %u",src,dst);
        check(label,ok && db<=-100,db,-100);
    }
}
void rejected(const char* label,const Matrix& h,uint32_t src,uint32_t dst)
{
    Result result;result.matrix=make(3);result.sampleRate=123;result.additionalLatencySamples=42;std::string error="old";
    const bool ok=aura::IrResampler::convert(h,src,dst,result,error);
    check(label,!ok && !error.empty() && error!="old" && result.sampleRate==0 && result.additionalLatencySamples==0
          && std::all_of(result.matrix.begin(),result.matrix.end(),[](auto& v){return v.empty();}));
}
}
int main()
{
    std::cout<<std::setprecision(17)<<"{\"scope\":\"Offline IR SRC only: independent finite DTFT, all rational source impulse phases, selected images/stopband and resource failures. No asset codec, product graph/worker/endpoint, subjective or ARM qualification.\",\"cases\":[\n";
    constexpr std::array<uint32_t,6> originalRates{44100,48000,88200,96000,176400,192000};
    for(uint32_t src:originalRates)for(uint32_t dst:originalRates)
    {
        if(src!=dst)phaseQualification(src,dst);
        else
        {
            auto h=make(17);for(auto& v:h){v[0]=-0.0f;v[1]=std::numeric_limits<float>::denorm_min();v[16]=-.1234567f;}
            Result result;bool ok=convert(h,src,dst,result)&&result.additionalLatencySamples==0 && result.sampleRate==dst;
            if(ok)for(size_t p=0;p<4;++p)for(size_t n=0;n<17;++n)ok &= std::bit_cast<uint32_t>(h[p][n])==std::bit_cast<uint32_t>(result.matrix[p][n]);
            check("same-rate bitcopy includes negative zero and subnormal",ok);
        }
        sparseQualification(src,dst);
    }
    check("all thirty rational source-phase counts covered",phases==3305,phases,3305);
    // Preserve the original 30-pair qualification/count above. The newly
    // supported processing destinations add 12 pairs and 587 source phases;
    // Preserve this historical denominator before adding new source domains.
    const auto originalPhases=phases;
    for(uint32_t src:originalRates)for(uint32_t dst:{352800u,384000u})
    {
        phaseQualification(src,dst);
        sparseQualification(src,dst);
    }
    check("all twelve new internal destination source-phase counts covered",phases-originalPhases==587,phases-originalPhases,587);
    for(uint32_t src:{352800u,384000u})for(uint32_t dst:aura::internalProcessingSampleRates)
    {
        phaseQualification(src,dst);
        sparseQualification(src,dst);
    }
    check("device and original-asset domains now admit both high rates within the existing internal ceiling",aura::audioSampleRates.size()==8
        &&aura::audioSampleRates.back()==384000&&aura::internalProcessingSampleRates.size()==8
        &&aura::supportedAudioSampleRate(352800)&&aura::supportedAudioSampleRate(384000)
        &&!aura::supportedAudioSampleRate(768000)&&!aura::supportedInternalProcessingSampleRate(768000));
    auto h=make(1);h[0][0]=1;auto bad=h;bad[0].clear();rejected("empty",bad,44100,48000);
    bad=h;bad[1].push_back(0);rejected("unequal",bad,44100,48000);
    bad=h;bad[1][0]=std::numeric_limits<float>::quiet_NaN();rejected("NaN",bad,44100,48000);
    bad=h;bad[2][0]=std::numeric_limits<float>::infinity();rejected("infinite",bad,44100,48000);
    rejected("unsupported source rate",h,12345,48000);rejected("unsupported destination rate",h,48000,768000);
    for(uint32_t rate:{352800u,384000u})
    { Result copy;check("high-rate original identity copy",convert(h,rate,rate,copy)&&copy.matrix==h&&copy.additionalLatencySamples==0); }
    rejected("off-nominal internal destination rejects",h,48000,383999);
    bad=make(131073);rejected("oversized raw",bad,48000,48000);
    // Exact size boundary for every rate pair, derived without product helpers.
    for(uint32_t src:aura::audioSampleRates)for(uint32_t dst:aura::internalProcessingSampleRates)
    {
        size_t low=1,high=131072;
        while(low<high){const size_t mid=(low+high+1)/2;if(expectedLength(mid,src,dst)<=131072)low=mid;else high=mid-1;}
        h=make(low);h[0].back()=.125f;Result result;char label[100];std::snprintf(label,sizeof(label),"maximum nontrimmed size %u to %u",src,dst);
        check(label,convert(h,src,dst,result)&&result.matrix[0].size()==expectedLength(low,src,dst),double(low),131072);
        h=make(low+1);std::snprintf(label,sizeof(label),"size after boundary rejects %u to %u",src,dst);rejected(label,h,src,dst);
    }
    // Large finite coefficients may become unrepresentable after reconstruction;
    // this must fail rather than silently replace that coefficient with zero.
    h=make(1024);for(auto& v:h)std::fill(v.begin(),v.end(),std::numeric_limits<float>::max());
    rejected("converted float overflow",h,96000,44100);
    for(uint32_t dst:aura::internalProcessingSampleRates)
    {
        h=make(17);h[0][0]=1;Result result;std::string error;
        injection::calls=0;const bool initial=aura::IrResampler::convert(h,48000,dst,result,error);const auto count=injection::calls;
        check("offline allocation count nonzero",initial && count>0 && count<20,double(count),20);
        for(size_t position=0;position<count;++position)
        {
            result.matrix=make(3);result.sampleRate=123;
            injection::failAfter=int(position);const bool ok=aura::IrResampler::convert(h,48000,dst,result,error);injection::failAfter=-1;
            const bool cleared=result.sampleRate==0 && result.additionalLatencySamples==0 && std::all_of(result.matrix.begin(),result.matrix.end(),[](auto& v){return v.empty();});
            char label[100];std::snprintf(label,sizeof(label),"allocation failure %u position%zu",dst,position);
            check(label,!ok && cleared && !error.empty() && aura::IrResampler::convert(h,48000,dst,result,error));
        }
    }
    h=make(19);h[0][18]=.5f;Result result;convert(h,44100,44100,result);const auto original=result.matrix;
    check("source may alias destination without losing IR",convert(result.matrix,44100,48000,result));
    Result separate;check("aliased conversion equals independent conversion",convert(original,44100,48000,separate) && result.matrix==separate.matrix && result.additionalLatencySamples==separate.additionalLatencySamples);
    std::cout<<"\n],\"checks\":"<<checks<<",\"failed\":"<<failed<<",\"inputPhases\":"<<phases<<",\"worstComplex\":"<<worstComplex<<",\"worstDc\":"<<worstDc<<",\"worstTimingSamples\":"<<worstTiming<<",\"worstImageDb\":"<<worstImage<<",\"worstFoldDb\":"<<worstFold<<"}\n";
    return failed?1:0;
}
