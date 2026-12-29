#include "audio/StereoObservation.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace aura
{
namespace
{
using Stereo=std::array<std::vector<float>,2>;
Stereo constant(std::size_t frames,float left,float right)
{return {std::vector<float>(frames,left),std::vector<float>(frames,right)};}
Stereo randomSignal(std::size_t frames)
{
    Stereo result=constant(frames,0,0);std::uint32_t seed=0x91674823u;
    for(std::size_t i=0;i<frames;++i)for(std::size_t channel=0;channel<2;++channel)
    {
        seed=1664525u*seed+1013904223u;
        result[channel][i]=float(2*(double(seed)/4294967295.-.5));
        if(i%139==0)result[channel][i]=-0.f;
    }
    return result;
}
bool sameBits(const Stereo& left,const Stereo& right)
{
    for(std::size_t channel=0;channel<2;++channel)
    {
        if(left[channel].size()!=right[channel].size())return false;
        for(std::size_t i=0;i<left[channel].size();++i)
            if(std::bit_cast<std::uint32_t>(left[channel][i])!=std::bit_cast<std::uint32_t>(right[channel][i]))return false;
    }
    return true;
}
bool sameSnapshot(const StereoObservation& left,const StereoObservation& right)
{
    return left.frames==right.frames&&left.validSignal==right.validSignal&&left.validCorrelation==right.validCorrelation
        &&std::bit_cast<std::uint64_t>(left.leftRms)==std::bit_cast<std::uint64_t>(right.leftRms)
        &&std::bit_cast<std::uint64_t>(left.rightRms)==std::bit_cast<std::uint64_t>(right.rightRms)
        &&std::bit_cast<std::uint64_t>(left.correlation)==std::bit_cast<std::uint64_t>(right.correlation);
}
bool empty(const StereoObservation& value)
{return sameSnapshot(value,{});}
struct CompensatedSum
{
    long double sum=0,correction=0;
    void add(long double value)
    {
        const auto corrected=value-correction;const auto next=sum+corrected;
        correction=(next-sum)-corrected;sum=next;
    }
};
StereoObservation oracle(const Stereo& input,std::size_t first,std::size_t count)
{
    CompensatedSum left,right,dot;StereoObservation result;result.frames=first+count;result.validSignal=true;
    for(std::size_t i=first;i<first+count;++i)
    {
        const long double l=input[0][i],r=input[1][i];
        if(!std::isfinite(l)||!std::isfinite(r)){result.validSignal=false;continue;}
        left.add(l*l);right.add(r*r);dot.add(l*r);
    }
    if(!result.validSignal)return result;
    result.leftRms=double(std::sqrt(left.sum/count));result.rightRms=double(std::sqrt(right.sum/count));
    result.validCorrelation=result.leftRms>1e-6&&result.rightRms>1e-6;
    if(result.validCorrelation)result.correlation=double(dot.sum/std::sqrt(left.sum*right.sum));
    return result;
}
void processRange(StereoObservationMeter& meter,const Stereo& input,std::size_t first,std::size_t last,bool split)
{
    constexpr std::array<std::size_t,8> packets{1,7,127,8192,31,509,256,17};std::size_t packet=0;
    while(first<last)
    {
        const auto size=std::min(split?packets[packet++%packets.size()]:last-first,last-first);
        meter.process(input[0].data()+first,input[1].data()+first,size);first+=size;
    }
}
}

juce::var runStereoObservationTests()
{
    juce::Array<juce::var> cases;int failed=0;double maximumNormalizedError=0;
    const auto check=[&](const juce::String& name,bool passed)
    {
        auto* item=new juce::DynamicObject();item->setProperty("name",name);item->setProperty("passed",passed);
        cases.add(juce::var(item));if(!passed)++failed;
    };
    const auto agrees=[&](const StereoObservation& actual,const StereoObservation& expected,std::size_t window)
    {
        const auto normalized=[](double actualValue,double expectedValue)
        {return std::abs(actualValue-expectedValue)/std::max(1.,std::abs(expectedValue));};
        const double error=std::max({normalized(actual.leftRms,expected.leftRms),normalized(actual.rightRms,expected.rightRms),normalized(actual.correlation,expected.correlation)});
        maximumNormalizedError=std::max(maximumNormalizedError,error);
        // Conservative forward-error allowance for N naive double additions,
        // followed by normalization; independent oracle uses compensated sums.
        const double tolerance=8*double(window)*std::numeric_limits<double>::epsilon();
        return actual.frames==expected.frames&&actual.validSignal==expected.validSignal&&actual.validCorrelation==expected.validCorrelation
            &&std::isfinite(actual.leftRms)&&std::isfinite(actual.rightRms)&&std::isfinite(actual.correlation)
            &&error<=tolerance&&actual.correlation>=-1&&actual.correlation<=1;
    };
    StereoObservationMeter unprepared;StereoObservation snapshot;
    check("new meter has coherent empty snapshot",unprepared.read(snapshot)&&empty(snapshot));
    const auto before=constant(20,.5f,-.5f);unprepared.process(before[0].data(),before[1].data(),20);
    check("unprepared PCM is ignored",unprepared.read(snapshot)&&empty(snapshot));
    // The output meter follows the actual built-in processing rate while its
    // window remains exactly 300 ms, including the two whole-chain 4x rates.
    constexpr std::array<double,8> rates{44100,48000,88200,96000,176400,192000,352800,384000};
    for(double rate:rates)
    {
        const auto suffix=" at "+juce::String(int(rate));const auto window=std::size_t(std::round(rate*.3));
        StereoObservationMeter meter;check("prepare supported rate clears snapshot"+suffix,meter.prepare(rate)&&meter.read(snapshot)&&empty(snapshot));
        for(int mode=0;mode<5;++mode)
        {
            auto input=constant(window,0,0);
            for(std::size_t i=0;i<window;++i)
            {
                const float bipolar=(i%2==0?.25f:-.25f);
                if(mode==0){input[0][i]=bipolar;input[1][i]=bipolar;}
                if(mode==1){input[0][i]=bipolar;input[1][i]=-bipolar;}
                if(mode==2){input[0][i]=bipolar;input[1][i]=3*bipolar;}
                if(mode==3){input[0][i]=-.25f;input[1][i]=.75f;}
                if(mode==4&&i<window-window%4){input[0][i]=i%2==0?.5f:-.5f;input[1][i]=i%4<2?.25f:-.25f;}
            }
            const auto saved=input;meter.reset();processRange(meter,input,0,window,true);
            const auto expected=oracle(input,0,window);const bool read=meter.read(snapshot);
            check("analytic mono anti-phase unequal-gain DC or orthogonal case "+juce::String(mode)+suffix,read&&agrees(snapshot,expected,window));
            const double correlation=mode==1||mode==3?-1:mode==4?0:1;
            check("uncentered correlation analytic endpoint case "+juce::String(mode)+suffix,snapshot.validSignal&&snapshot.validCorrelation&&std::abs(snapshot.correlation-correlation)<=8*std::numeric_limits<double>::epsilon());
            check("observation leaves all input bits unchanged case "+juce::String(mode)+suffix,sameBits(input,saved));
        }

        const float nearThreshold=1e-6f,aboveThreshold=std::nextafter(nearThreshold,std::numeric_limits<float>::infinity());
        const std::array<std::array<float,2>,6> levels{{{0,0},{.5f,0},{0,.5f},{nearThreshold,.5f},{.5f,nearThreshold},{aboveThreshold,aboveThreshold}}};
        for(std::size_t level=0;level<levels.size();++level)
        {
            auto input=constant(window,levels[level][0],levels[level][1]);meter.reset();processRange(meter,input,0,window,false);
            const auto expected=oracle(input,0,window);
            check("silence single-channel and threshold-neighbor case "+juce::String(int(level))+suffix,meter.read(snapshot)&&agrees(snapshot,expected,window)&&snapshot.validSignal&&snapshot.validCorrelation==(level==5));
        }
        auto finiteExtrema=constant(window,std::numeric_limits<float>::max(),-std::numeric_limits<float>::max());
        meter.reset();processRange(meter,finiteExtrema,0,window,false);
        check("finite float extrema have finite RMS and negative-unit correlation"+suffix,meter.read(snapshot)&&agrees(snapshot,oracle(finiteExtrema,0,window),window)&&snapshot.validCorrelation&&std::abs(snapshot.correlation+1)<=8*std::numeric_limits<double>::epsilon());

        auto input=randomSignal(3*window+window/2+3);const auto saved=input;
        StereoObservationMeter whole,split;whole.prepare(rate);split.prepare(rate);
        processRange(whole,input,0,input[0].size(),false);processRange(split,input,0,input[0].size(),true);
        StereoObservation wholeSnapshot,splitSnapshot;
        const bool readWhole=whole.read(wholeSnapshot),readSplit=split.read(splitSnapshot);
        check("seeded packet partitions give exactly identical complete-window snapshot"+suffix,readWhole&&readSplit&&sameSnapshot(wholeSnapshot,splitSnapshot)&&agrees(wholeSnapshot,oracle(input,2*window,window),window));
        check("seeded read-only observation preserves signed-zero PCM"+suffix,sameBits(input,saved));

        meter.reset();processRange(meter,input,0,window-1,true);
        check("no snapshot before first full300ms window"+suffix,meter.read(snapshot)&&empty(snapshot));
        meter.process(nullptr,nullptr,0);meter.process(nullptr,input[1].data(),17);meter.process(input[0].data(),nullptr,17);
        check("empty and null-pointer calls cannot advance a window"+suffix,meter.read(snapshot)&&empty(snapshot));
        processRange(meter,input,window-1,window,false);StereoObservation firstSnapshot;
        check("last sample publishes exactly one full window"+suffix,meter.read(firstSnapshot)&&agrees(firstSnapshot,oracle(input,0,window),window));
        processRange(meter,input,window,2*window-1,false);
        check("partial next window retains prior coherent snapshot"+suffix,meter.read(snapshot)&&sameSnapshot(snapshot,firstSnapshot));
        processRange(meter,input,2*window-1,2*window,false);
        check("next window replaces metrics with cumulative frame position"+suffix,meter.read(snapshot)&&agrees(snapshot,oracle(input,window,window),window));
        meter.reset();check("reset clears completed and partial histories"+suffix,meter.read(snapshot)&&empty(snapshot));
        processRange(meter,input,0,window-1,false);check("reset restarts300ms counting"+suffix,meter.read(snapshot)&&empty(snapshot));
        meter.release();check("release clears snapshot"+suffix,meter.read(snapshot)&&empty(snapshot));
        processRange(meter,input,0,window,false);check("released observation ignores PCM"+suffix,meter.read(snapshot)&&empty(snapshot));
        check("reprepare clears snapshot and restarts exact window"+suffix,meter.prepare(rate)&&meter.read(snapshot)&&empty(snapshot));
        processRange(meter,input,0,window,false);check("reprepared PCM agrees with independent oracle"+suffix,meter.read(snapshot)&&agrees(snapshot,oracle(input,0,window),window));

        // Ephemeral freshness must not use frames: the same frame position is
        // legitimately published again after reset or prepare. Keep numeric
        // equality/oracle checks independent of this publication identity.
        StereoObservationMeter freshness;StereoObservation prior,freshSnapshot;
        bool publicationReads=true;
        const auto readPublication=[&](StereoObservation& value){publicationReads=freshness.read(value)&&publicationReads;};
        readPublication(prior);freshness.prepare(rate);readPublication(freshSnapshot);
        check("prepare advances an even publication identity"+suffix,empty(freshSnapshot)&&freshSnapshot.publication!=prior.publication&&(freshSnapshot.publication&1u)==0);
        const auto preparedPublication=freshSnapshot.publication;
        processRange(freshness,input,0,window-1,true);readPublication(freshSnapshot);
        check("partial initial window keeps publication identity"+suffix,empty(freshSnapshot)&&freshSnapshot.publication==preparedPublication);
        processRange(freshness,input,window-1,window,false);readPublication(freshSnapshot);
        check("full window advances coherent publication identity"+suffix,freshSnapshot.frames==window&&freshSnapshot.validSignal&&freshSnapshot.publication!=preparedPublication&&(freshSnapshot.publication&1u)==0);
        const auto firstFreshSnapshot=freshSnapshot;
        readPublication(prior);freshness.process(nullptr,nullptr,0);readPublication(freshSnapshot);
        check("read and empty process cannot create freshness"+suffix,sameSnapshot(freshSnapshot,prior)&&freshSnapshot.publication==prior.publication);
        freshness.reset();readPublication(freshSnapshot);
        check("reset clears metrics and advances publication identity"+suffix,empty(freshSnapshot)&&freshSnapshot.publication!=firstFreshSnapshot.publication&&(freshSnapshot.publication&1u)==0);
        const auto resetPublication=freshSnapshot.publication;
        processRange(freshness,input,0,window-1,false);readPublication(freshSnapshot);
        check("partial post-reset window keeps reset publication identity"+suffix,empty(freshSnapshot)&&freshSnapshot.publication==resetPublication);
        processRange(freshness,input,window-1,window,false);readPublication(freshSnapshot);
        check("same frame position after reset has distinct fresh publication"+suffix,sameSnapshot(freshSnapshot,firstFreshSnapshot)&&freshSnapshot.publication!=firstFreshSnapshot.publication&&freshSnapshot.publication!=resetPublication&&(freshSnapshot.publication&1u)==0);
        const auto resetFullPublication=freshSnapshot.publication;
        freshness.prepare(rate);readPublication(freshSnapshot);
        check("reprepare clears metrics and advances publication identity"+suffix,empty(freshSnapshot)&&freshSnapshot.publication!=resetFullPublication&&(freshSnapshot.publication&1u)==0);
        const auto repreparedPublication=freshSnapshot.publication;
        processRange(freshness,input,0,window,false);readPublication(freshSnapshot);
        check("same frame position after reprepare has distinct fresh publication"+suffix,sameSnapshot(freshSnapshot,firstFreshSnapshot)&&freshSnapshot.publication!=firstFreshSnapshot.publication&&freshSnapshot.publication!=resetFullPublication&&freshSnapshot.publication!=repreparedPublication&&(freshSnapshot.publication&1u)==0);
        check("all focused publication reads succeed without a concurrent writer"+suffix,publicationReads);

        for(const float fault:{std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity(),-std::numeric_limits<float>::infinity()})for(std::size_t channel=0;channel<2;++channel)for(const auto position:{std::size_t(0),window/2,window-1})
        {
            auto invalid=constant(2*window,.25f,.5f);invalid[channel][position]=fault;const auto original=invalid;
            meter.reset();processRange(meter,invalid,0,window,true);
            check("nonfinite sample invalidates entire window at position "+juce::String(std::uint64_t(position))+suffix,meter.read(snapshot)&&snapshot.frames==window&&!snapshot.validSignal&&!snapshot.validCorrelation&&snapshot.leftRms==0&&snapshot.rightRms==0&&snapshot.correlation==0);
            processRange(meter,invalid,window,2*window,true);
            check("next finite window recovers without invalid history"+suffix,meter.read(snapshot)&&agrees(snapshot,oracle(invalid,window,window),window)&&snapshot.validSignal&&snapshot.validCorrelation);
            check("nonfinite input payload bits remain unchanged"+suffix,sameBits(invalid,original));
        }
    }
    for(double rate:{0.,22050.,48000.1,352800.1,std::nextafter(384000.,0.),768000.,std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()})
    {
        unprepared.prepare(48000);const auto data=constant(14400,.25f,.5f);unprepared.process(data[0].data(),data[1].data(),data[0].size());
        check("unsupported rate rejects and clears an existing snapshot",!unprepared.prepare(rate)&&unprepared.read(snapshot)&&empty(snapshot));
        unprepared.process(data[0].data(),data[1].data(),data[0].size());check("failed prepare stays inactive",unprepared.read(snapshot)&&empty(snapshot));
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));result->setProperty("maximumNormalizedError",maximumNormalizedError);
    result->setProperty("claimLimit","Read-only fixed300ms RMS and uncentered dot correlation including DC; analytic endpoints and independent compensated-sum oracle, eight internal rates, exact packet snapshots and lifecycle/fault checks. Reader bounded attempts and seq_cst ordering inspected; concurrent publication scheduling, allocation interception, realtime deadlines, acoustic width and whole-chain monitoring are not qualified.");
    return juce::var(result);
}
}
