#include "audio/MatrixConvolver.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <new>
#include <vector>
#ifdef _MSC_VER
#include <malloc.h>
#endif

namespace allocation
{
thread_local bool watch=false;
thread_local size_t adds=0,removes=0;
thread_local int failAfter=-1;
void* get(size_t bytes)
{
    if(watch) ++adds;
    if(failAfter>=0 && failAfter--==0) throw std::bad_alloc();
    if(auto* p=std::malloc(std::max(size_t(1),bytes))) return p;
    throw std::bad_alloc();
}
void put(void* p) noexcept { if(p && watch) ++removes;std::free(p); }
void* aligned(size_t bytes,size_t alignment)
{
    if(watch) ++adds;
#ifdef _MSC_VER
    auto* p=_aligned_malloc(std::max(size_t(1),bytes),alignment);
#else
    void* p=nullptr;
    if(posix_memalign(&p,alignment,std::max(size_t(1),bytes))!=0) p=nullptr;
#endif
    if(p) return p;
    throw std::bad_alloc();
}
void putAligned(void* p) noexcept
{
    if(p && watch) ++removes;
#ifdef _MSC_VER
    _aligned_free(p);
#else
    std::free(p);
#endif
}
}
void* operator new(size_t n) {return allocation::get(n);}
void* operator new[](size_t n) {return allocation::get(n);}
void operator delete(void* p) noexcept {allocation::put(p);}
void operator delete[](void* p) noexcept {allocation::put(p);}
void operator delete(void* p,size_t) noexcept {allocation::put(p);}
void operator delete[](void* p,size_t) noexcept {allocation::put(p);}
void* operator new(size_t n,std::align_val_t a) {return allocation::aligned(n,size_t(a));}
void* operator new[](size_t n,std::align_val_t a) {return allocation::aligned(n,size_t(a));}
void operator delete(void* p,std::align_val_t) noexcept {allocation::putAligned(p);}
void operator delete[](void* p,std::align_val_t) noexcept {allocation::putAligned(p);}
void operator delete(void* p,size_t,std::align_val_t) noexcept {allocation::putAligned(p);}
void operator delete[](void* p,size_t,std::align_val_t) noexcept {allocation::putAligned(p);}

namespace
{
int checks=0,failures=0;
bool first=true;
void check(const char* name,bool pass,double maximum=0,double rms=0,double cpu=0)
{
    if(!first) std::cout<<",\n";
    first=false;++checks;failures+=!pass;
    std::cout<<"{\"name\":\""<<name<<"\",\"passed\":"<<(pass?"true":"false")
             <<",\"maxError\":"<<maximum<<",\"rms\":"<<rms<<",\"processMaxUs\":"<<cpu<<"}";
}
struct Tap {size_t index;float value;};
void numerical(size_t length,int mode,int pattern)
{
    aura::MatrixConvolver::Matrix h;
    std::array<std::vector<Tap>,4> taps;
    for(auto& path:h) path.resize(length);
    for(size_t p=0;p<4;++p)
    {
        auto add=[&](size_t n,float value){h[p][n]+=value;};
        if(mode==1) {if(p==0 || p==3)add(0,1);}
        else if(mode==2) {if(p==1 || p==2)add(length-1,float(p==1 ? .31 : -.27));}
        else if(mode==8)
        {
            if(p==0 || p==3)
                for(size_t n=0;n<length;++n)
                    add(n,float(std::sin(double((n+1)*(p+2))*.731)*.04/std::sqrt(double(length))));
            else std::fill(h[p].begin(),h[p].end(),-0.0f);
        }
        else if(mode==9)
        {if(p==0 || p==3){add(length-1,.03f);add(length/2,-.02f);}}
        else if(mode==4 || length>513)
        {add(length-1,float(.03*(p+1)));add(length/2,float(-.02*(p+1)));add(std::min(length-1,size_t(49)),float(.11*(p+1)));}
        else if(mode!=3)
            for(size_t n=0;n<length;++n)
                add(n,float((std::sin(double((n+1)*(p+2))*.731)+.2*std::cos(double(n+p)*.153))*.04/std::sqrt(double(length))));
        for(size_t n=0;n<length;++n)if(h[p][n]!=0)taps[p].push_back({n,h[p][n]});
    }
    aura::MatrixConvolver kernel;
    const bool prepared=kernel.prepare(h);
    const size_t inputLength=1024,total=inputLength+length+256+3;
    std::array<std::vector<float>,2> input,output;
    std::array<std::vector<double>,2> reference;
    for(size_t c=0;c<2;++c){input[c].resize(total);output[c].resize(total);reference[c].resize(total);}
    uint32_t random=0x8386ce09;
    for(size_t n=0;n<inputLength;++n)for(size_t c=0;c<2;++c)
    {
        random=1664525u*random+1013904223u;
        float sample=float(double(random)/4294967296.0-.5);
        if(mode==5 && c==1)sample=-input[0][n];
        if((mode==6 && c==1)||(mode==7 && c==0))sample=0;
        input[c][n]=sample;
    }
    // Independent direct time-domain oracle. Never calls product FFT/helpers.
    for(size_t p=0;p<4;++p)for(auto tap:taps[p])for(size_t n=0;n<inputLength;++n)
        reference[p/2][n+tap.index+256]+=double(tap.value)*double(input[p%2][n]);
    const size_t blocks[]={1,7,17,255,256,257,511,8192};
    for(int repeat=0;repeat<2;++repeat)
    {
        allocation::adds=allocation::removes=0;allocation::watch=true;kernel.reset();allocation::watch=false;
        bool noAlloc=allocation::adds==0 && allocation::removes==0;
        double maximum=0,sum=0,maxUs=0;
        size_t ordinal=0;
        for(size_t start=0;start<total;)
        {
            const size_t n=std::min(total-start,pattern==0?size_t(256):blocks[ordinal++%8]);
            if(pattern==2)for(size_t c=0;c<2;++c)std::copy_n(input[c].data()+start,n,output[c].data()+start);
            allocation::adds=allocation::removes=0;
            const auto begin=std::chrono::steady_clock::now();allocation::watch=true;
            kernel.process(pattern==2?output[0].data()+start:input[0].data()+start,
                           pattern==2?output[1].data()+start:input[1].data()+start,
                           output[0].data()+start,output[1].data()+start,n);
            allocation::watch=false;const auto end=std::chrono::steady_clock::now();
            noAlloc &= allocation::adds==0 && allocation::removes==0;
            maxUs=std::max(maxUs,std::chrono::duration<double,std::micro>(end-begin).count());
            start+=n;
        }
        for(size_t c=0;c<2;++c)for(size_t n=0;n<total;++n)
        {double e=double(output[c][n])-reference[c][n];maximum=std::max(maximum,std::abs(e));sum+=e*e;}
        const double rms=std::sqrt(sum/double(total*2));
        char label[120];std::snprintf(label,sizeof(label),"direct len%zu mode%d pattern%d repeat%d",length,mode,pattern,repeat);
        check(label,prepared && kernel.isPrepared() && kernel.irLength()==length && maximum<=1e-5 && rms<=1e-6,maximum,rms,maxUs);
        std::snprintf(label,sizeof(label),"allocation len%zu mode%d pattern%d repeat%d",length,mode,pattern,repeat);
        check(label,noAlloc);
    }
}

void liveNumerical(size_t length,int kind,size_t request,int pattern,size_t fade)
{
    using Core=aura::MatrixConvolver;
    Core::Matrix oldMatrix,newMatrix;
    for(auto& path:oldMatrix)path.resize(length);
    for(auto& path:newMatrix)path.resize(length);
    for(size_t p=0;p<4;++p)
    {
        if(kind==0)
            for(size_t n=0;n<length;++n)
            {
                oldMatrix[p][n]=float(std::sin(double((n+1)*(p+2))*.731)*.04/std::sqrt(double(length)));
                newMatrix[p][n]=float(std::cos(double((n+3)*(p+1))*.291)*.03/std::sqrt(double(length)));
            }
        else
        {
            // Change exact-zero activity and diagonal/general classifications;
            // late taps expose a missing previous-overlap input after ring wrap.
            if(kind!=1 || p==0 || p==3)
            {oldMatrix[p][0]=float(.07*(p+1));oldMatrix[p][length-1]+=float(-.04*(p+1));}
            if(kind!=3 && (kind!=2 || p==0 || p==3))
            {newMatrix[p][length/2]=float(-.06*(p+1));newMatrix[p][length-1]+=float(.03*(p+1));}
        }
    }
    Core live,oldCore,newCore;
    Core::PreparedKernel next;
    bool good=live.prepareLive(oldMatrix) && oldCore.prepare(oldMatrix) && newCore.prepare(newMatrix)
        && Core::prepareKernel(newMatrix,next);
    const auto* initial=live.activeKernel();
    good &= initial && !live.transitionPending()
        && live.preparedInputHistorySamples()==(size_t(1)+(length-1)/256+3)*256-1
        && oldCore.preparedInputHistorySamples()+256==live.preparedInputHistorySamples();
    const size_t inputLength=request+fade+256+17,total=inputLength+length+256+3;
    std::array<std::vector<float>,2> input,oldOutput,newOutput,actual;
    for(size_t c=0;c<2;++c)
    {input[c].resize(total);oldOutput[c].resize(total);newOutput[c].resize(total);actual[c].resize(total);}
    uint32_t random=0x142ce90b;
    for(size_t n=0;n<inputLength;++n)for(size_t c=0;c<2;++c)
    {random=1664525u*random+1013904223u;input[c][n]=float(double(random)/4294967296.0-.5);}
    // Both independent static cores see the complete, continuously warm input.
    oldCore.process(input[0].data(),input[1].data(),oldOutput[0].data(),oldOutput[1].data(),total);
    newCore.process(input[0].data(),input[1].data(),newOutput[0].data(),newOutput[1].data(),total);
    const size_t blocks[]={1,7,257,17,511,255,8192,256};
    const size_t fadeStart=(request/256+1)*256,completed=fadeStart+fade;
    size_t ordinal=0;
    bool requested=false,noAlloc=true;
    for(size_t start=0;start<total;)
    {
        if(start==request)
        {
            allocation::adds=allocation::removes=0;allocation::watch=true;
            const bool accepted=live.beginTransition(next,fade);
            const bool secondRefused=!live.beginTransition(next,fade);
            live.process(input[0].data()+start,input[1].data()+start,actual[0].data()+start,actual[1].data()+start,0);
            allocation::watch=false;
            noAlloc &= allocation::adds==0 && allocation::removes==0;
            good &= accepted && secondRefused && live.transitionTarget()==&next && live.activeKernel()==initial;
            requested=true;
        }
        size_t count=std::min(total-start,blocks[ordinal++%8]);
        if(start<request)count=std::min(count,request-start);
        // Force acknowledgement observations immediately before and at completion.
        if(start<completed)count=std::min(count,completed-start);
        if(pattern)for(size_t c=0;c<2;++c)std::copy_n(input[c].data()+start,count,actual[c].data()+start);
        allocation::adds=allocation::removes=0;allocation::watch=true;
        live.process(pattern?actual[0].data()+start:input[0].data()+start,
                     pattern?actual[1].data()+start:input[1].data()+start,
                     actual[0].data()+start,actual[1].data()+start,count);
        allocation::watch=false;
        noAlloc &= allocation::adds==0 && allocation::removes==0;
        start+=count;
        if(requested)good &= live.activeKernel()==(start>=completed?&next:initial)
            && live.transitionPending()==(start<completed);
    }
    double maximum=0,sum=0;
    bool stationaryExact=true;
    for(size_t c=0;c<2;++c)for(size_t n=0;n<total;++n)
    {
        const double weight=n<fadeStart?0:n>=completed?1:double(n-fadeStart+1)/double(fade);
        const double expected=(1-weight)*double(oldOutput[c][n])+weight*double(newOutput[c][n]);
        const double error=double(actual[c][n])-expected;
        maximum=std::max(maximum,std::abs(error));sum+=error*error;
        if(n<fadeStart || n>=completed)
            stationaryExact &= std::bit_cast<uint32_t>(actual[c][n])
                ==std::bit_cast<uint32_t>(n<fadeStart?oldOutput[c][n]:newOutput[c][n]);
    }
    const double rms=std::sqrt(sum/double(total*2));
    char label[160];std::snprintf(label,sizeof(label),"live warm oracle len%zu kind%d request%zu inplace%d fade%zu",length,kind,request,pattern,fade);
    check(label,good && requested && stationaryExact && maximum<=1e-5 && rms<=1e-6,maximum,rms);
    std::snprintf(label,sizeof(label),"live no callback allocation len%zu kind%d request%zu inplace%d fade%zu",length,kind,request,pattern,fade);
    check(label,noAlloc);
    // After a completed transition, reset preserves the acknowledged external
    // kernel and starts the same stream as a fresh static target, without frees.
    allocation::adds=allocation::removes=0;allocation::watch=true;live.reset();allocation::watch=false;
    good=live.activeKernel()==&next && !live.transitionPending() && allocation::adds==0 && allocation::removes==0;
    newCore.reset();
    std::array<float,779> left{},right{},outLeft{},outRight{},refLeft{},refRight{};
    left[0]=.25f;right[7]=-.5f;
    live.process(left.data(),right.data(),outLeft.data(),outRight.data(),left.size());
    newCore.process(left.data(),right.data(),refLeft.data(),refRight.data(),left.size());
    for(size_t n=0;n<left.size();++n)good &= std::abs(outLeft[n]-refLeft[n])<=1e-6f && std::abs(outRight[n]-refRight[n])<=1e-6f;
    std::snprintf(label,sizeof(label),"live reset keeps completed target len%zu kind%d request%zu inplace%d fade%zu",length,kind,request,pattern,fade);
    check(label,good);
    live.release(); // End every external reference before next is destroyed.
}

void liveContracts()
{
    using Core=aura::MatrixConvolver;
    Core::Matrix matrix,other;
    for(auto& path:matrix)path.assign(257,.01f);
    for(auto& path:other)path.assign(256,.01f);
    Core::PreparedKernel firstKernel,second,wrong,empty;
    bool good=Core::prepareKernel(matrix,firstKernel) && Core::prepareKernel(matrix,second) && Core::prepareKernel(other,wrong);
    Core core;
    good &= !core.beginTransition(firstKernel,20) && core.prepare(matrix) && !core.beginTransition(firstKernel,20)
        && core.prepareLive(matrix) && !core.beginTransition(empty,20) && !core.beginTransition(wrong,20)
        && !core.beginTransition(firstKernel,0) && !core.beginTransition(*core.activeKernel(),20);
    const auto* original=core.activeKernel();
    good &= core.beginTransition(firstKernel,960) && !core.beginTransition(second,960);
    allocation::adds=allocation::removes=0;allocation::watch=true;core.reset();allocation::watch=false;
    good &= !core.transitionPending() && core.activeKernel()==original && allocation::adds==0 && allocation::removes==0;
    good &= core.beginTransition(second,960);
    std::array<float,300> input{},left{},right{};
    core.process(input.data(),input.data(),left.data(),right.data(),input.size());
    good &= core.transitionPending() && core.activeKernel()==original && !core.beginTransition(firstKernel,1);
    allocation::adds=allocation::removes=0;allocation::watch=true;core.reset();allocation::watch=false;
    good &= !core.transitionPending() && core.activeKernel()==original && allocation::adds==0 && allocation::removes==0;
    core.release();
    good &= !core.activeKernel() && !core.transitionTarget() && !core.transitionPending() && !core.isPrepared();
    good &= core.prepareLive(matrix) && core.beginTransition(firstKernel,1);
    std::array<float,257> more{};
    core.process(more.data(),more.data(),more.data(),right.data(),more.size());
    good &= core.activeKernel()==&firstKernel && !core.transitionPending();
    core.release();
    good &= Core::prepareKernel(other,firstKernel) && firstKernel.irLength()==256;
    auto bad=other;bad[2][0]=std::numeric_limits<float>::quiet_NaN();
    good &= !Core::prepareKernel(bad,firstKernel) && !firstKernel.isPrepared();
    check("live rejection reset pending fading release and offthread kernel reuse contracts",good);
    for(int position=0;position<8;++position)
    {
        const bool initial=core.prepareLive(matrix);
        allocation::failAfter=position;
        const bool replacement=core.prepareLive(matrix);
        allocation::failAfter=-1;
        char label[110];std::snprintf(label,sizeof(label),"live allocation failure position%d invalidates references and recovers",position);
        check(label,initial && !replacement && !core.isPrepared() && !core.activeKernel()
            && !core.transitionPending() && core.prepareLive(matrix));
    }
}

void liveSequence()
{
    using Core=aura::MatrixConvolver;
    std::array<Core::Matrix,3> matrices;
    for(size_t k=0;k<3;++k)for(size_t p=0;p<4;++p)
    {
        auto& path=matrices[k][p];path.resize(513);
        path[(p*79+k*31)%513]=float(.09*double(k+1)-.03*double(p));
        path[512]=float(.02*double(p+1)-.01*double(k));
    }
    Core core;
    Core::PreparedKernel b,c;
    bool good=core.prepareLive(matrices[0]) && Core::prepareKernel(matrices[1],b) && Core::prepareKernel(matrices[2],c);
    const auto* original=core.activeKernel();
    const std::array<const Core::PreparedKernel*,3> kernels{original,&b,&c};
    constexpr size_t total=3072+513+256+3;
    std::array<std::vector<float>,2> input,actual;
    std::array<std::array<std::vector<float>,2>,3> reference;
    for(size_t channel=0;channel<2;++channel)
    {
        input[channel].resize(total);actual[channel].resize(total);
        for(size_t n=0;n<3072;++n)input[channel][n]=float(.2*std::sin(double(n+channel*13)*.431));
        for(auto& pair:reference)pair[channel].resize(total);
    }
    for(size_t k=0;k<3;++k)
    {
        Core stable;good &= stable.prepare(matrices[k]);
        stable.process(input[0].data(),input[1].data(),reference[k][0].data(),reference[k][1].data(),total);
    }
    // A->B->C->A, followed by A->B->A. Queue immediately after an earlier fade
    // finishes mid-partition, including a one-frame transition back to owned A.
    const size_t requests[]{177,273,1025,1281,2496};
    const size_t fades[]{17,513,1,960,257};
    const size_t targets[]{1,2,0,1,0};
    const size_t blocks[]{17,511,1,257,8192,255,7};
    size_t next=0,ordinal=0,active=0,completion=0;
    bool noAlloc=true;
    for(size_t start=0;start<total;)
    {
        if(next<5 && start==requests[next])
        {
            good &= core.activeKernel()==kernels[active] && !core.transitionPending();
            allocation::adds=allocation::removes=0;allocation::watch=true;
            const bool accepted=core.beginTransition(*kernels[targets[next]],fades[next]);
            allocation::watch=false;noAlloc &= allocation::adds==0 && allocation::removes==0;
            good &= accepted;
            completion=(start/256+1)*256+fades[next];
            ++next;
        }
        size_t count=std::min(total-start,blocks[ordinal++%7]);
        if(next<5)count=std::min(count,requests[next]-start);
        if(completion>start)count=std::min(count,completion-start);
        for(size_t channel=0;channel<2;++channel)std::copy_n(input[channel].data()+start,count,actual[channel].data()+start);
        allocation::adds=allocation::removes=0;allocation::watch=true;
        core.process(actual[0].data()+start,actual[1].data()+start,actual[0].data()+start,actual[1].data()+start,count);
        allocation::watch=false;noAlloc &= allocation::adds==0 && allocation::removes==0;
        start+=count;
        if(completion && start==completion)
        {active=targets[next-1];good &= core.activeKernel()==kernels[active] && !core.transitionPending();}
    }
    double maximum=0;
    for(size_t channel=0;channel<2;++channel)for(size_t n=0;n<total;++n)
    {
        double expected=reference[0][channel][n];
        size_t previous=0;
        for(size_t step=0;step<5;++step)
        {
            const size_t begin=(requests[step]/256+1)*256;
            if(n<begin)break;
            const double weight=std::min(1.,double(n-begin+1)/double(fades[step]));
            expected=(1-weight)*double(reference[previous][channel][n])+weight*double(reference[targets[step]][channel][n]);
            previous=targets[step];
        }
        maximum=std::max(maximum,std::abs(double(actual[channel][n])-expected));
    }
    check("live A B C A B A completed transitions match continuously warm matrix outputs",good && maximum<=1e-6,maximum);
    check("live repeated transitions and in-place rendering allocate and free nothing",noAlloc);
    good=core.beginTransition(b,1);
    std::array<float,300> silence{},left{},right{};
    core.process(silence.data(),silence.data(),left.data(),right.data(),silence.size());
    good &= core.activeKernel()==&b && !core.transitionPending() && core.beginTransition(c,960);
    core.process(silence.data(),silence.data(),left.data(),right.data(),silence.size());
    good &= core.activeKernel()==&b && core.transitionPending();
    allocation::adds=allocation::removes=0;allocation::watch=true;core.reset();allocation::watch=false;
    good &= core.activeKernel()==&b && !core.transitionTarget() && !core.transitionPending()
        && allocation::adds==0 && allocation::removes==0;
    check("live reset midfade retains last completed external kernel and cancels candidate",good);
    core.release();
}
}
int main()
{
    std::cout<<std::setprecision(17)<<"{\"scope\":\"Portable numerical matrix only; no IR decode/SRC/state/product graph/worker/endpoint or subjective sound qualification. Operator-new/delete counters cover current-thread C++ allocation, not malloc hooks or external threads. CPU is machine-specific observed max only.\",\"cases\":[\n";
    check("frozen latency256 partition256",aura::MatrixConvolver::latencySamples==256 && aura::MatrixConvolver::partition==256);
    for(size_t n:{size_t(1),size_t(17),size_t(255),size_t(256),size_t(257),size_t(511),size_t(512),size_t(513)})
        for(int mode=0;mode<9;++mode)for(int pattern=0;pattern<3;++pattern)numerical(n,mode,pattern);
    for(size_t n:{size_t(4096),size_t(16384),size_t(131072)})for(int pattern:{1,2})numerical(n,4,pattern);
    for(int pattern:{1,2})numerical(131072,9,pattern);
    for(size_t length:{size_t(1),size_t(257),size_t(513)})
        for(int kind=0;kind<4;++kind)for(size_t phase:{size_t(0),size_t(1),size_t(255)})for(int pattern:{0,1})
            liveNumerical(length,kind,length+768+phase,pattern,kind==0?size_t(1):size_t(960));
    for(size_t request:{size_t(0),size_t(1),size_t(255),size_t(256),size_t(257)})liveNumerical(513,0,request,1,257);
    for(size_t length:{size_t(4096),size_t(16384),size_t(131072)})
        for(int kind:{1,2})liveNumerical(length,kind,length+1023,1,960);
    liveContracts();
    liveSequence();
    aura::MatrixConvolver kernel; aura::MatrixConvolver::Matrix valid;
    for(auto& v:valid)v={1};
    auto rejected=[&](const char* name,const aura::MatrixConvolver::Matrix& bad)
    {
        const bool initial=kernel.prepare(valid);const bool result=kernel.prepare(bad);
        std::array<float,19> l{},r{},ol{},oright{};l.fill(.25f);r.fill(-.5f);ol.fill(3);oright.fill(3);
        allocation::adds=allocation::removes=0;allocation::watch=true;
        kernel.process(l.data(),r.data(),ol.data(),oright.data(),l.size());allocation::watch=false;
        bool zero=std::all_of(ol.begin(),ol.end(),[](float x){return x==0;}) && std::all_of(oright.begin(),oright.end(),[](float x){return x==0;});
        check(name,initial && !result && !kernel.isPrepared() && zero && allocation::adds==0 && allocation::removes==0);
    };
    auto bad=valid;bad[0].clear();rejected("empty IR rejects and invalidates old ready kernel",bad);
    bad=valid;bad[1].push_back(0);rejected("unequal path lengths reject",bad);
    bad=valid;bad[2][0]=std::numeric_limits<float>::quiet_NaN();rejected("NaN IR rejects",bad);
    bad=valid;bad[3][0]=std::numeric_limits<float>::infinity();rejected("infinite IR rejects",bad);
    bad=valid;for(auto& v:bad)v.resize(aura::MatrixConvolver::maxIrSamples+1);rejected("oversized path rejects without truncating",bad);
    // Each of the six spectrum allocations and the active-list allocation can fail. The previous
    // ready kernel must not survive and partially built storage must release.
    for(int position=0;position<7;++position)
    {
        const bool initial=kernel.prepare(valid);
        allocation::failAfter=position;
        const bool replacement=kernel.prepare(valid);
        allocation::failAfter=-1;
        char label[100];std::snprintf(label,sizeof(label),"allocation failure position%d invalidates then recovers",position);
        const bool invalid=!kernel.isPrepared() && kernel.irLength()==0;
        check(label,initial && !replacement && invalid && kernel.prepare(valid));
    }
    {
        aura::MatrixConvolver::Matrix tiny;
        for(auto& path:tiny) path.resize(1025);
        tiny[0][512]=std::numeric_limits<float>::denorm_min();
        tiny[3][1024]=-std::numeric_limits<float>::denorm_min();
        std::array<float,1400> input{},left{},right{};
        input[0]=std::numeric_limits<float>::max()*.125f;
        const bool prepared=kernel.prepare(tiny);
        kernel.process(input.data(),input.data(),left.data(),right.data(),input.size());
        const auto expected=double(std::numeric_limits<float>::denorm_min())*double(input[0]);
        check("exact-zero pruning retains subnormal taps and late partitions",prepared && left[768]>0 && right[1280]<0
            && std::abs(double(left[768])-expected)<1e-12 && std::abs(double(right[1280])+expected)<1e-12
            && kernel.irLength()==1025 && kernel.preparedInputHistorySamples()==1791);
    }
    {
        aura::MatrixConvolver::Matrix cross;
        for(auto& path:cross) path.resize(1025);
        cross[0][0]=cross[3][0]=.25f;
        cross[1][512]=std::numeric_limits<float>::denorm_min();
        cross[2][1024]=-std::numeric_limits<float>::denorm_min();
        std::array<float,1400> left{},right{},outLeft{},outRight{};
        right[0]=std::numeric_limits<float>::max()*.125f;
        const bool prepared=kernel.prepare(cross);
        kernel.process(left.data(),right.data(),outLeft.data(),outRight.data(),left.size());
        const auto expected=double(cross[1][512])*double(right[0]);
        check("subnormal cross path cannot select diagonal accumulation",prepared && outLeft[768]>0
            && std::abs(double(outLeft[768])-expected)<1e-12 && kernel.preparedInputHistorySamples()==1791);
        // Reuse the same object across both classifications, then reset without
        // discarding its prepared response. No stale specialization may survive.
        for(auto& path:cross) std::fill(path.begin(),path.end(),0.0f);
        cross[0][0]=cross[3][0]=.5f;
        const bool diagonalPrepared=kernel.prepare(cross);kernel.reset();
        kernel.process(left.data(),right.data(),outLeft.data(),outRight.data(),left.size());
        check("replacement from matrix to diagonal clears old cross history",diagonalPrepared
            && std::all_of(outLeft.begin(),outLeft.end(),[](float x){return x==0;}) && outRight[256]==right[0]*.5f);
    }
    check("release invalidates ready state",kernel.prepare(valid));kernel.release();check("released not prepared",!kernel.isPrepared());
    std::array<float,800> in{},outL{},outR{};in[0]=std::numeric_limits<float>::infinity();in[1]=std::numeric_limits<float>::quiet_NaN();in[2]=.25f;
    check("fresh prepare after release",kernel.prepare(valid));kernel.process(in.data(),in.data(),outL.data(),outR.data(),in.size());
    check("nonfinite input is zero and finite history survives",std::all_of(outL.begin(),outL.end(),[](float x){return std::isfinite(x);}) && outL[256]==0 && outL[257]==0 && std::abs(outL[258]-.5f)<=1e-6);
    // A non-zero constant exercises DC gain independently of random test data.
    in.fill(.125f);kernel.reset();kernel.process(in.data(),in.data(),outL.data(),outR.data(),in.size());
    check("four unity paths preserve expected summed DC",std::abs(outL[600]-.25f)<=1e-6 && std::abs(outR[600]-.25f)<=1e-6);
    for(auto& v:valid)v[0]=std::numeric_limits<float>::max();
    kernel.prepare(valid);in.fill(2);kernel.process(in.data(),in.data(),outL.data(),outR.data(),in.size());
    check("unrepresentable output boundary returns finite zero",std::all_of(outL.begin(),outL.end(),[](float x){return std::isfinite(x);}) && outL[600]==0);
    std::cout<<"\n],\"checks\":"<<checks<<",\"failed\":"<<failures<<"}\n";
    return failures ? 1 : 0;
}
