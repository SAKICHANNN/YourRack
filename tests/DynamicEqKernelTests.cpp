#include "audio/DynamicEqKernel.h"
#include "audio/DynamicEqMorph.h"
#include <bit>
#include <cstdint>
#include <iostream>
#include <vector>
#define DynamicEqKernel LegacyDynamicEqKernelV1
#include "reference/DynamicEqKernelV1.h"
#undef DynamicEqKernel

namespace
{
int cases = 0, failed = 0;
double largestImpulseError = 0;
void check(bool result, const char* name)
{
    ++cases;
    if (!result) { ++failed; std::cerr << "FAIL: " << name << '\n'; }
}
bool same(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t n = 0; n < a.size(); ++n)
        if (std::bit_cast<std::uint32_t>(a[n]) != std::bit_cast<std::uint32_t>(b[n])) return false;
    return true;
}
struct ReferenceBandpass
{
    double b0, a1, a2, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    ReferenceBandpass(double rate, double hz, double q)
    {
        // Independent W3C constant-0dB-peak BPF, Direct Form I.
        const double omega = 2 * std::numbers::pi_v<double> * hz / rate;
        const double alpha = std::sin(omega) / (2 * q);
        b0 = alpha / (1 + alpha); a1 = -2 * std::cos(omega) / (1 + alpha);
        a2 = (1 - alpha) / (1 + alpha);
    }
    double tick(double x)
    {
        const double y = b0 * (x - x2) - a1 * y1 - a2 * y2;
        x2 = x1; x1 = x; y2 = y1; y1 = y; return y;
    }
};
}

int main()
{
    using Kernel = aura::DynamicEqKernel;
    Kernel::Controls neutral, active; active.rangeDb = 12; active.thresholdDb = -24;
    for (const double rate : {8000., 44100., 48000., 96000., 192000., 384000.})
        for (const double hz : {20., 1000., std::min(20000., .4 * rate)})
            for (const double q : {.3, 1., 8.})
            {
                Kernel kernel; ReferenceBandpass reference(rate, hz, q);
                bool ok = kernel.prepare(rate, hz, q, neutral);
                for (int n = 0; n < 4096; ++n)
                {
                    const double x = n == 0 ? 1 : 0;
                    const double error = std::abs(kernel.bandpass(0, x) - reference.tick(x));
                    largestImpulseError = std::max(largestImpulseError, error); ok &= error < 2e-9;
                }
                check(ok, "TPT impulse matches independent DFI across rate/frequency/Q");
            }

    for (const double rate : {8000., 44100., 48000., 96000., 384000.})
        for (const double hz : {20., 1000., std::min(20000., .449 * rate)})
            for (const double q : {.3, 1., 8.})
            {
                ReferenceBandpass reference(rate, hz, q);
                const double cut = 1 - std::pow(10., -24. / 20);
                double absoluteGain = 1 - cut * reference.tick(1);
                for (int n = 0; n < 400000; ++n) absoluteGain += cut * std::abs(reference.tick(0));
                const double bound = Kernel::samplePeakGainBound(rate, hz, q);
                check(std::isfinite(bound) && bound >= std::max(1., absoluteGain) - 1e-8
                    && bound - absoluteGain < .12, "fixed headroom bounds an independent sign-aligned impulse sum");
            }
    check(std::isnan(Kernel::samplePeakGainBound(44100., 20000., 1.)), "headroom refuses a shape the processor cannot prepare");

    std::vector<float> input(8192), right(8192);
    std::uint32_t random = 17;
    for (std::size_t n = 0; n < input.size(); ++n)
    {
        random ^= random << 13; random ^= random >> 17; random ^= random << 5;
        input[n] = n % 37 == 0 ? -0.f : float(int(random % 20001) - 10000) / 20000;
        right[n] = -input[n];
    }
    Kernel kernel; check(kernel.prepare(48000, 1000, 1, neutral), "neutral prepares");
    auto l = input, r = right;
    check(kernel.process(l.data(), r.data(), l.size()) && same(l, input) && same(r, right)
        && kernel.reductionDb() == 0, "neutral preserves all float bits including signed zero");
    check(kernel.detectorDb() > -90, "neutral keeps detector history warm");
    check(kernel.setControls(active), "live controls enable attenuation without resetting history");
    float warmL = .1f, warmR = -.1f;
    check(kernel.process(&warmL, &warmR, 1) && kernel.reductionDb() > 0, "warm detector responds on first enabled sample");

    Kernel whole, split;
    whole.prepare(48000, 1000, 1, active); split.prepare(48000, 1000, 1, active);
    l = input; r = right; auto splitL = l, splitR = r;
    bool splitOk = whole.process(l.data(), r.data(), l.size());
    for (std::size_t n = 0; n < splitL.size();)
    {
        const auto length = std::min(std::size_t(1 + n % 211), splitL.size() - n);
        splitOk &= split.process(splitL.data() + n, splitR.data() + n, length); n += length;
    }
    check(splitOk && same(l, splitL) && same(r, splitR) && whole.reductionDb() == split.reductionDb(), "arbitrary blocks are bit-identical");
    bool linked = true;
    for (std::size_t n = 0; n < l.size(); ++n) linked &= l[n] == -r[n];
    check(linked, "antiphase stereo retains exact common gain");

    auto futureL = input, futureR = right;
    for (std::size_t n = 4096; n < input.size(); ++n) { futureL[n] = .9f; futureR[n] = .3f; }
    Kernel future; future.prepare(48000, 1000, 1, active);
    future.process(futureL.data(), futureR.data(), futureL.size());
    check(std::equal(l.begin(), l.begin() + 4096, futureL.begin(), [](float x,float y){return std::bit_cast<std::uint32_t>(x)==std::bit_cast<std::uint32_t>(y);})
        && std::equal(r.begin(), r.begin() + 4096, futureR.begin(), [](float x,float y){return std::bit_cast<std::uint32_t>(x)==std::bit_cast<std::uint32_t>(y);}), "different future cannot change identical prefix");

    // A pinned saturated envelope gives a static bell whose centre gain is known.
    Kernel::Controls full = active; full.thresholdDb = -90; full.ratio = 20; full.attackMs = .1;
    Kernel steady; steady.prepare(48000, 1000, 1, full);
    std::vector<float> tone(48000), other(48000);
    for (std::size_t n = 0; n < tone.size(); ++n) tone[n] = other[n] = float(.5 * std::sin(2 * std::numbers::pi_v<double> * n / 48));
    const auto originalTone = tone;
    steady.process(tone.data(), other.data(), tone.size());
    double inEnergy = 0, outEnergy = 0;
    for (std::size_t n = 24000; n < tone.size(); ++n) { inEnergy += double(originalTone[n]) * originalTone[n]; outEnergy += double(tone[n]) * tone[n]; }
    const double measuredDb = 10 * std::log10(outEnergy / inEnergy);
    check(std::abs(measuredDb + 12) < .02 && std::abs(steady.reductionDb() - 12) < 1e-8, "actual centre attenuation matches 12dB independent target");
    check(std::abs(steady.detectorDb() - 20 * std::log10(.5 / std::sqrt(2.))) < .05, "linked band RMS matches known steady sine within detector ripple");
    steady.setControls(neutral);
    std::vector<float> release(192000, .1f), releaseRight = release;
    check(steady.process(release.data(), releaseRight.data(), release.size()) && steady.reductionDb() == 0
        && release.back() == .1f && releaseRight.back() == .1f, "return to neutral releases then reaches exact dry");

    auto bad = active; bad.ratio = std::numeric_limits<double>::quiet_NaN();
    const auto controlsBefore = whole.currentControls();
    check(!whole.setControls(bad) && whole.currentControls() == controlsBefore, "invalid live controls reject atomically");
    check(!whole.prepare(8000, 20000, 1, active) && whole.isPrepared()
        && whole.currentControls() == controlsBefore, "unrepresentable shape rejects without silent clamping");
    float nan = std::numeric_limits<float>::quiet_NaN(), finite = .1f;
    check(!whole.process(&nan, &finite, 1) && whole.processingFailed() && nan == 0 && finite == 0, "nonfinite input clears output and latches failure");
    whole.reset(); check(whole.process(nullptr, nullptr, 0) && !whole.processingFailed(), "explicit reset clears fault and permits empty block");
    whole.release(); check(!whole.process(nullptr, nullptr, 0), "released kernel refuses processing");
    using Morph = aura::DynamicEqMorph;
    for (double rate : {8000.,44100.,48000.,96000.,192000.,384000.})
    {
        Morph m;const Morph::Shape destination{std::min(20000.,.4*rate),8};
        m.prepare(rate,{1000,1},neutral);m.setShape(destination);
        auto untouchedL=input,untouchedR=right;
        const bool ok=m.process(untouchedL.data(),untouchedR.data(),untouchedL.size());
        check(ok&&same(untouchedL,input)&&same(untouchedR,right)
            &&m.sourceShape()==destination&&!m.isTransitioning(),"neutral shape morph is exact dry at every rate");
    }
    Morph moving;moving.prepare(48000,{1000,1},full);
    Kernel sourceReference,destinationReference;
    sourceReference.prepare(48000,1000,1,full);destinationReference.prepare(48000,3000,2,full);
    auto warmLeft=input,warmRight=right,referenceLeft=input,referenceRight=right;
    moving.process(warmLeft.data(),warmRight.data(),2400);
    sourceReference.process(referenceLeft.data(),referenceRight.data(),2400);
    moving.setShape({3000,2});
    check(moving.isTransitioning()&&moving.sourceShape()==Morph::Shape{1000,1}
        &&moving.destinationShape()==Morph::Shape{3000,2},"new shape begins without replacing warm source");
    bool referenceMatch=true;double maximumMorphError=0;
    for(std::size_t n=0;n<1080;++n)
    {
        float actualL=input[n],actualR=right[n],oldL=actualL,oldR=actualR,newL=actualL,newR=actualR;
        sourceReference.process(&oldL,&oldR,1);destinationReference.process(&newL,&newR,1);
        moving.process(&actualL,&actualR,1);
        const double weight=std::min(1.,double(n+1)/960);
        const float expectedL=n>=959?newL:float((1-weight)*oldL+weight*newL);
        const float expectedR=n>=959?newR:float((1-weight)*oldR+weight*newR);
        maximumMorphError=std::max({maximumMorphError,std::abs(double(actualL)-expectedL),std::abs(double(actualR)-expectedR)});
        referenceMatch&=std::abs(double(actualL)-expectedL)<1e-7&&std::abs(double(actualR)-expectedR)<1e-7;
    }
    check(referenceMatch&&!moving.isTransitioning()&&moving.sourceShape()==Morph::Shape{3000,2},
        "manual morph matches independent fixed-bank rendered crossfade and adopts destination");
    moving.setShape({400,3});float frameL=.1f,frameR=-.1f;moving.process(&frameL,&frameR,1);
    moving.setShape({2000,.5});
    check(moving.destinationShape()==Morph::Shape{400,3}&&moving.requestedShape()==Morph::Shape{2000,.5},
        "retarget keeps current transition intact and retains latest shape");
    auto transitionL=input,transitionR=right;
    moving.process(transitionL.data(),transitionR.data(),959);
    check(moving.isTransitioning()&&moving.sourceShape()==Morph::Shape{400,3}
        &&moving.destinationShape()==Morph::Shape{2000,.5},"latest queued shape starts immediately after adoption");
    moving.process(transitionL.data(),transitionR.data(),960);
    check(!moving.isTransitioning()&&moving.sourceShape()==Morph::Shape{2000,.5},"final target completes within two fades");
    auto untouched=moving;
    check(!moving.setShape({40000,1})&&!moving.setControls(bad),"invalid requests reject during normal operation");
    auto rejectedL=input,rejectedR=right,copyL=input,copyR=right;
    moving.process(rejectedL.data(),rejectedR.data(),512);untouched.process(copyL.data(),copyR.data(),512);
    check(std::equal(rejectedL.begin(),rejectedL.begin()+512,copyL.begin())
        &&std::equal(rejectedR.begin(),rejectedR.begin()+512,copyR.begin()),"rejected controls leave PCM history unchanged");
    Morph blocks,oneSample;blocks.prepare(48000,{1000,1},active);oneSample.prepare(48000,{1000,1},active);
    blocks.setShape({80,8});oneSample.setShape({80,8});
    auto blocksL=input,blocksR=right,oneL=input,oneR=right;
    blocks.process(blocksL.data(),blocksR.data(),blocksL.size());
    for(std::size_t n=0;n<oneL.size();++n)oneSample.process(&oneL[n],&oneR[n],1);
    check(same(blocksL,oneL)&&same(blocksR,oneR),"shape transition is block independent");
    moving.setShape({20,8});moving.setShape({1200,2});moving.reset();
    check(!moving.isTransitioning()&&moving.sourceShape()==Morph::Shape{1200,2}
        &&moving.sourceReductionDb()==0,"reset adopts latest intent and clears histories without resurrecting old shape");
    nan=std::numeric_limits<float>::quiet_NaN();finite=.5f;
    check(!moving.process(&nan,&finite,1)&&nan==0&&finite==0&&moving.processingFailed(),"morph propagates first kernel fault and clears output");
    finite=.5f;float later=.25f;
    check(!moving.process(&finite,&later,1)&&finite==0&&later==0,"latched failure cannot leak dry input on later blocks");
    moving.reset();finite=.5f;later=.25f;
    check(moving.process(&finite,&later,1)&&!moving.processingFailed(),"explicit reset recovers morph fault");
    moving.release();finite=.5f;later=.25f;
    check(!moving.process(&finite,&later,1)&&finite==0&&later==0,"unprepared morph clears every supplied output buffer");
    // An immediately queued A->B->A must retain the continuously processed A.
    const Kernel::Controls returningControls{-12,4,12,.1,100};
    Morph returning;returning.prepare(48000,{1000,1},returningControls);
    Kernel warmA,coldB;warmA.prepare(48000,1000,1,returningControls);
    coldB.prepare(48000,3000,2,returningControls);
    const auto sampleAt=[](std::size_t n){return float(.5*std::sin(2*std::numbers::pi_v<double>*double(n)/48));};
    for(std::size_t n=0;n<48000;++n)
    {
        float ml=sampleAt(n),mr=ml,al=ml,ar=ml;
        returning.process(&ml,&mr,1);warmA.process(&al,&ar,1);
    }
    returning.setShape({3000,2});
    double returnMaximumError=0,returnedInitialCut=0;
    for(std::size_t n=0;n<1920;++n)
    {
        if(n==240)returning.setShape({1000,1});
        float ml=sampleAt(48000+n),mr=ml,al=ml,ar=ml,bl=ml,br=ml;
        warmA.process(&al,&ar,1);coldB.process(&bl,&br,1);
        const double weight=n<960?double(n+1)/960:double(n-959)/960;
        const float expected=n<960?(n==959?bl:float((1-weight)*al+weight*bl))
                                    :(n==1919?al:float((1-weight)*bl+weight*al));
        returning.process(&ml,&mr,1);
        returnMaximumError=std::max(returnMaximumError,std::abs(double(ml)-expected));
        if(n==959)returnedInitialCut=returning.destinationReductionDb();
    }
    check(returnMaximumError<1e-7,"immediate queued return matches continuously warm original fixed-bank PCM");
    check(returnedInitialCut>1,"immediate queued return retains established gain reduction rather than resetting it");
    check(!returning.isTransitioning()&&returning.sourceShape()==Morph::Shape{1000,1},"queued return adopts requested original shape within two fades");
    // Returning later is different: inactive A missed samples. It must match
    // a fresh fixed bank rather than resurrect its obsolete saved history.
    Morph lateReturn;lateReturn.prepare(48000,{1000,1},returningControls);
    for(std::size_t n=0;n<48000;++n)
    {float l=sampleAt(n),r=l;lateReturn.process(&l,&r,1);}
    Kernel lateB;lateB.prepare(48000,3000,2,returningControls);
    lateReturn.setShape({3000,2});
    for(std::size_t n=0;n<1440;++n)
    {
        float l=sampleAt(48000+n),r=l,bl=l,br=l;
        lateReturn.process(&l,&r,1);lateB.process(&bl,&br,1);
    }
    Kernel freshA;freshA.prepare(48000,1000,1,returningControls);
    lateReturn.setShape({1000,1});
    check(lateReturn.destinationReductionDb()==0,"later return resets an inactive bank that missed input samples");
    double lateReturnMaximumError=0;
    for(std::size_t n=0;n<960;++n)
    {
        float l=sampleAt(49440+n),r=l,al=l,ar=l,bl=l,br=l;
        freshA.process(&al,&ar,1);lateB.process(&bl,&br,1);
        const double weight=double(n+1)/960;
        const float expected=n==959?al:float((1-weight)*bl+weight*al);
        lateReturn.process(&l,&r,1);
        lateReturnMaximumError=std::max(lateReturnMaximumError,std::abs(double(l)-expected));
    }
    check(lateReturnMaximumError<1e-7,"later return matches cold-bank reference rather than stale-history reuse");
    // Exact historical arithmetic is the compatibility contract, not only a
    // transfer-function resemblance. Frozen original is a separate class.
    for (const double rate : {8000.,44100.,48000.,96000.,192000.,384000.})
    {
        Kernel current;aura::LegacyDynamicEqKernelV1 legacy;
        Kernel::Controls c;c.rangeDb=12;
        auto oldControls=[&]{return aura::LegacyDynamicEqKernelV1::Controls{c.thresholdDb,c.ratio,c.rangeDb,c.attackMs,c.releaseMs};};
        bool exact=current.prepare(rate,1000,1,c)&&legacy.prepare(rate,1000,1,oldControls());
        for(int n=0;n<8192;++n)
        {
            if(n==1000){c.thresholdDb=-36;c.ratio=8;c.rangeDb=18;}
            if(n==4000)c.rangeDb=0;
            if(n==6000){c.rangeDb=12;c.attackMs=1;c.releaseMs=70;}
            if(n==1000||n==4000||n==6000){current.setControls(c);legacy.setControls(oldControls());}
            float l=n%127==0?-0.f:float(.2*std::sin(n*.137)+.07*std::cos(n*.019)),r=-l,ol=l,orr=r;
            exact&=current.process(&l,&r,1)&&legacy.process(&ol,&orr,1)
                &&std::bit_cast<std::uint32_t>(l)==std::bit_cast<std::uint32_t>(ol)
                &&std::bit_cast<std::uint32_t>(r)==std::bit_cast<std::uint32_t>(orr)
                &&current.reductionDb()==legacy.reductionDb();
        }
        check(exact,"default detector preserves original PCM and GR across rate/control changes");
    }
    {
        Kernel current;Kernel::Controls c;c.rangeDb=0;
        aura::DynamicEqMorph unchangedShape;
        current.prepare(48000,80,1,c);unchangedShape.prepare(48000,{80,1},c);
        ReferenceBandpass left(48000,80,1),right(48000,80,1);
        const double p=std::exp(-1./480),q=std::exp(-1./240),attack=std::exp(-1./480),release=std::exp(-1./4800);
        double pl=0,pr=0,fl=0,fr=0,sl=0,sr=0,cut=0,maxError=0,maxCutError=0;
        bool retained=true,noShape=true,neutralExact=true,morphExact=true;
        for(int n=0;n<72000;++n)
        {
            if(n==12000){c.rangeDb=12;c.dualStageDetector=true;}
            if(n==24000)c.dualStageDetector=false;
            if(n==36000)c.dualStageDetector=true;
            if(n==48000)c.rangeDb=0;
            if(n==12000||n==24000||n==36000||n==48000)
            {
                const double before=current.reductionDb();current.setControls(c);unchangedShape.setControls(c);
                retained&=current.reductionDb()==before;
            }
            float l=float(.25*std::sin(2*std::numbers::pi_v<double>*80*n/48000)),r=-l,ml=l,mr=r;
            const float inputL=l,inputR=r;
            const double bl=left.tick(l),br=right.tick(r);
            pl=p*pl+(1-p)*bl*bl;pr=p*pr+(1-p)*br*br;
            fl=q*fl+(1-q)*bl*bl;fr=q*fr+(1-q)*br*br;sl=q*sl+(1-q)*fl;sr=q*sr+(1-q)*fr;
            const double level=10*std::log10(std::max(1e-30,c.dualStageDetector?std::max(sl,sr):std::max(pl,pr)));
            const double wanted=std::min(c.rangeDb,std::max(0.,level-c.thresholdDb)*(1-1/c.ratio));
            const double pole=wanted>cut?attack:release;cut=pole*cut+(1-pole)*wanted;
            if(wanted==0&&cut<1e-9)cut=0;
            const double gain=std::pow(10.,-cut/20);
            const float expectedL=cut==0?l:float(l+(gain-1)*bl),expectedR=cut==0?r:float(r+(gain-1)*br);
            current.process(&l,&r,1);unchangedShape.process(&ml,&mr,1);
            maxError=std::max({maxError,std::abs(double(l)-expectedL),std::abs(double(r)-expectedR)});
            maxCutError=std::max(maxCutError,std::abs(current.reductionDb()-cut));
            noShape&=!unchangedShape.isTransitioning();
            morphExact&=std::bit_cast<std::uint32_t>(l)==std::bit_cast<std::uint32_t>(ml)&&std::bit_cast<std::uint32_t>(r)==std::bit_cast<std::uint32_t>(mr);
            if(n<12000)neutralExact&=std::bit_cast<std::uint32_t>(l)==std::bit_cast<std::uint32_t>(inputL)
                &&std::bit_cast<std::uint32_t>(r)==std::bit_cast<std::uint32_t>(inputR);
        }
        check(maxError<2e-7&&maxCutError<1e-7,"warm mode switches follow independent retained-envelope DF1 reference");
        check(retained,"mode changes retain current GR instead of resetting it");
        check(noShape&&morphExact,"mode propagates through morph banks without a shape transition");
        check(neutralExact,"neutral range stays exact dry while both observations warm");
        c.rangeDb=12;current.setControls(c);current.reset();Kernel fresh;fresh.prepare(48000,80,1,c);
        bool resetExact=true;
        for(int n=0;n<512;++n)
        {
            float l=float(.2*std::cos(n*.07)),r=-l,fl=l,fr=r;current.process(&l,&r,1);fresh.process(&fl,&fr,1);
            resetExact&=std::bit_cast<std::uint32_t>(l)==std::bit_cast<std::uint32_t>(fl)&&current.reductionDb()==fresh.reductionDb();
        }
        check(resetExact,"reset clears both detector histories to fresh dual-stage preparation");
        float badL[2]{.1f,std::numeric_limits<float>::quiet_NaN()},badR[2]{.1f,.2f};
        check(!current.process(badL,badR,2)&&current.processingFailed()&&std::abs(current.detectorDb()+300)<1e-9,
            "processing failure clears selected dual power history");
        current.release();
        check(!current.isPrepared()&&current.reductionDb()==0&&std::abs(current.detectorDb()+300)<1e-9,
            "release clears selected dual power history and readiness");
    }
    std::cout << "{\"cases\":" << cases << ",\"failed\":" << failed
        << ",\"largestImpulseError\":" << largestImpulseError << ",\"maximumMorphError\":" << maximumMorphError << ",\"centreGainDb\":" << measuredDb
        << ",\"returnMaximumError\":" << returnMaximumError << ",\"returnedInitialCut\":" << returnedInitialCut
        << ",\"lateReturnMaximumError\":" << lateReturnMaximumError << "}\n";
    return failed ? 1 : 0;
}
