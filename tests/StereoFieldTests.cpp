#include "audio/StereoFieldKernel.h"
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
struct Basis {double mid,side,gain;};
Basis basis(StereoFieldSettings settings)
{
    const double width=double(settings.widthPercent)/100;
    const double denominator=std::max(1.,width);
    return {1/denominator,width/denominator,std::pow(10.,double(settings.gainDb)/20)};
}
std::array<float,2> reference(float left,float right,Basis values)
{
    const double mid=(double(left)+double(right))/2,side=(double(left)-double(right))/2;
    return {float((values.mid*mid+values.side*side)*values.gain),float((values.mid*mid-values.side*side)*values.gain)};
}
// Independent M/S basis interpolation with analytic sample progress, rather
// than the producer's incremented direct-matrix coefficient recurrence.
struct RampReference
{
    Basis start,current,destination;StereoFieldSettings target;std::size_t length,elapsed=0;
    bool moving=false;
    RampReference(StereoFieldSettings settings,double rate)
        :start(basis(settings)),current(start),destination(start),target(settings),length(std::size_t(std::round(rate*.02))){}
    void set(StereoFieldSettings settings)
    {
        if(settings.widthPercent==target.widthPercent&&settings.gainDb==target.gainDb)return;
        target=settings;start=current;destination=basis(settings);elapsed=0;moving=true;
    }
    std::array<float,2> tick(float left,float right)
    {
        if(moving)
        {
            const double progress=double(++elapsed)/double(length);
            current={start.mid+(destination.mid-start.mid)*progress,start.side+(destination.side-start.side)*progress,start.gain+(destination.gain-start.gain)*progress};
            if(elapsed==length){current=destination;moving=false;}
        }
        return reference(left,right,current);
    }
};
Stereo source(std::size_t frames)
{
    Stereo result;for(auto& channel:result)channel.resize(frames);
    std::uint32_t seed=0x54836e91u;
    for(std::size_t i=0;i<frames;++i)for(std::size_t channel=0;channel<2;++channel)
    {
        seed=1664525u*seed+1013904223u;
        result[channel][i]=float((double(seed)/4294967295.-.5)*6);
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
bool sameSettings(StereoFieldSettings left,StereoFieldSettings right)
{
    return std::bit_cast<std::uint32_t>(left.widthPercent)==std::bit_cast<std::uint32_t>(right.widthPercent)
        &&std::bit_cast<std::uint32_t>(left.gainDb)==std::bit_cast<std::uint32_t>(right.gainDb);
}
double error(const Stereo& actual,const Stereo& expected)
{
    double maximum=0;
    for(std::size_t channel=0;channel<2;++channel)for(std::size_t i=0;i<actual[channel].size();++i)
    {
        if(!std::isfinite(actual[channel][i]))return std::numeric_limits<double>::infinity();
        maximum=std::max(maximum,std::abs(double(actual[channel][i])-double(expected[channel][i])));
    }
    return maximum;
}
bool peakBound(const Stereo& output,const Stereo& input)
{
    for(std::size_t i=0;i<input[0].size();++i)
    {
        const double bound=std::max(std::abs(double(input[0][i])),std::abs(double(input[1][i])));
        for(std::size_t channel=0;channel<2;++channel)
            if(!std::isfinite(output[channel][i])||std::abs(double(output[channel][i]))>bound)return false;
    }
    return true;
}
void runRange(StereoFieldKernel& kernel,Stereo& audio,std::size_t first,std::size_t last,bool split)
{
    constexpr std::array<std::size_t,8> sizes{1,7,11,127,8192,31,509,17};std::size_t packet=0;
    while(first<last)
    {
        const auto count=std::min(split?sizes[packet++%sizes.size()]:last-first,last-first);
        kernel.process(audio[0].data()+first,audio[1].data()+first,count);first+=count;
    }
}
void writeLE(std::array<std::uint8_t,12>& data,std::size_t offset,std::uint32_t value)
{for(unsigned byte=0;byte<4;++byte)data[offset+byte]=std::uint8_t(value>>(8*byte));}
}

juce::var runStereoFieldTests()
{
    juce::Array<juce::var> cases;int failed=0;double maximumError=0;
    const auto check=[&](const juce::String& name,bool passed)
    {
        auto* item=new juce::DynamicObject();item->setProperty("name",name);item->setProperty("passed",passed);
        cases.add(juce::var(item));if(!passed)++failed;
    };
    // Four float epsilons at the seeded input's fixed magnitude (3): permits
    // rounding of equivalent double matrix forms without changing criteria.
    constexpr double pcmTolerance=12*double(std::numeric_limits<float>::epsilon());
    const auto agrees=[&](const Stereo& actual,const Stereo& expected)
    {const auto measured=error(actual,expected);maximumError=std::max(maximumError,measured);return measured<=pcmTolerance;};
    // New internal rates run the same independent PCM and exact 20 ms ramp
    // oracles; no tolerance or output peak criterion is widened.
    constexpr std::array<double,8> rates{44100,48000,88200,96000,176400,192000,352800,384000};
    const auto original=source(4099);
    for(double rate:rates)
    {
        const auto suffix=" at "+juce::String(int(rate));
        Stereo neutral=original;
        constexpr std::array<float,8> special{0.f,-0.f,std::numeric_limits<float>::denorm_min(),-std::numeric_limits<float>::denorm_min(),std::numeric_limits<float>::min(),-std::numeric_limits<float>::min(),std::numeric_limits<float>::max(),-std::numeric_limits<float>::max()};
        for(std::size_t i=0;i<special.size();++i){neutral[0][i]=special[i];neutral[1][i]=special[special.size()-1-i];}
        const auto neutralOriginal=neutral;StereoFieldKernel direct;
        check("prepare supported rate"+suffix,direct.prepare({},rate)&&direct.isPrepared());
        runRange(direct,neutral,0,neutral[0].size(),true);
        check("neutral preserves every finite input bit including signed zero"+suffix,sameBits(neutral,neutralOriginal));
        direct.process(nullptr,nullptr,0);check("zero-frame processing remains prepared"+suffix,direct.isPrepared());

        for(float width:{0.f,25.f,100.f,125.f,200.f})for(float gain:{0.f,-3.f,-12.f})
        {
            const StereoFieldSettings settings{width,gain};StereoFieldKernel kernel,packets;
            const bool prepared=kernel.prepare(settings,rate)&&packets.prepare(settings,rate);
            auto actual=original,split=original,expected=original;
            for(std::size_t i=0;i<expected[0].size();++i)
            {
                const auto output=reference(original[0][i],original[1][i],basis(settings));
                expected[0][i]=output[0];expected[1][i]=output[1];
            }
            runRange(kernel,actual,0,actual[0].size(),false);runRange(packets,split,0,split[0].size(),true);
            check("independent normalized M/S width "+juce::String(width)+" trim "+juce::String(gain)+suffix,prepared&&agrees(actual,expected));
            check("seeded packets are bit-identical and per-frame peaks bounded width "+juce::String(width)+" trim "+juce::String(gain)+suffix,sameBits(actual,split)&&peakBound(actual,original));
        }
        for(float width:{0.f,100.f,200.f})
        {
            StereoFieldKernel monoKernel;monoKernel.prepare({width,0},rate);
            float left=.5f,right=.5f;monoKernel.process(&left,&right,1);
            const float expected=float(.5/std::max(1.,double(width)/100));
            check("mono channels remain equal with normalization width "+juce::String(width)+suffix,left==right&&left==expected);
        }
        StereoFieldKernel mono;mono.prepare({0,0},rate);float antiLeft=.75f,antiRight=-.75f;mono.process(&antiLeft,&antiRight,1);
        check("mono fold cancels an anti-phase pair"+suffix,antiLeft==0&&antiRight==0);
        StereoFieldKernel wide;wide.prepare({200,0},rate);float impulseLeft=1,impulseRight=0;wide.process(&impulseLeft,&impulseRight,1);
        check("200 percent first frame is exactly .75 and -.25 with no added delay"+suffix,impulseLeft==.75f&&impulseRight==-.25f);
        float silentLeft=0,silentRight=0;wide.process(&silentLeft,&silentRight,1);
        check("matrix has no delayed audio history"+suffix,silentLeft==0&&silentRight==0);

        const auto ramp=std::size_t(std::round(rate*.02));const auto frames=3*ramp+97;
        const auto rampInput=source(frames);auto expected=rampInput,whole=rampInput,split=rampInput;
        const StereoFieldSettings firstTarget{200,-12},secondTarget{0,-3},lastTarget{100,0};
        const std::array<std::size_t,4> positions{0,ramp/2+17,ramp/2+37,2*ramp+71};
        const std::array<StereoFieldSettings,4> targets{firstTarget,secondTarget,secondTarget,lastTarget};
        RampReference oracle({},rate);StereoFieldKernel smoothWhole,smoothSplit;
        smoothWhole.prepare({},rate);smoothSplit.prepare({},rate);
        bool accepted=true;
        for(std::size_t event=0;event<positions.size();++event)
        {
            accepted=smoothWhole.setSettings(targets[event])&&smoothSplit.setSettings(targets[event])&&accepted;
            oracle.set(targets[event]);const auto end=event+1<positions.size()?positions[event+1]:frames;
            for(auto i=positions[event];i<end;++i)
            {
                const auto output=oracle.tick(rampInput[0][i],rampInput[1][i]);expected[0][i]=output[0];expected[1][i]=output[1];
            }
            runRange(smoothWhole,whole,positions[event],end,false);runRange(smoothSplit,split,positions[event],end,true);
        }
        check("20ms coefficient and linear gain ramp with mid-ramp retarget and unchanged-target continuity"+suffix,accepted&&agrees(whole,expected));
        check("smoothed random packets are bit-identical and preserve per-frame peak bound"+suffix,sameBits(whole,split)&&peakBound(whole,rampInput));
        auto settled=neutralOriginal;runRange(smoothWhole,settled,0,settled[0].size(),true);
        check("settled neutral target again preserves all input bits"+suffix,sameBits(settled,neutralOriginal));

        StereoFieldKernel duration;duration.prepare({},rate);duration.setSettings({0,-12});
        const double endGain=std::pow(10.,-12./20);bool durationCorrect=true;
        for(std::size_t frame=1;frame<=ramp+1;++frame)
        {
            float left=1,right=0;duration.process(&left,&right,1);
            const double progress=std::min(1.,double(frame)/double(ramp));
            const double expectedGain=1+(endGain-1)*progress;
            durationCorrect=std::abs(double(left)-(1-.5*progress)*expectedGain)<=pcmTolerance
                &&std::abs(double(right)-.5*progress*expectedGain)<=pcmTolerance&&durationCorrect;
        }
        check("ramp starts on first sample and reaches exact target at20ms"+suffix,durationCorrect);
        duration.setSettings({200,-6});duration.process(&silentLeft,&silentRight,1);duration.reset();
        float resetLeft=1,resetRight=0;duration.process(&resetLeft,&resetRight,1);
        const auto resetExpected=reference(1,0,basis({200,-6}));
        check("reset adopts latest target immediately without a stale ramp"+suffix,resetLeft==resetExpected[0]&&resetRight==resetExpected[1]);
        duration.release();check("release clears prepared status and rejects edits"+suffix,!duration.isPrepared()&&!duration.setSettings({100,0}));
        resetLeft=1;resetRight=-1;duration.process(&resetLeft,&resetRight,1);
        check("released processing clears both channels"+suffix,resetLeft==0&&resetRight==0);
        check("reprepare discards old ramp and target"+suffix,duration.prepare({},rate));
        resetLeft=-0.f;resetRight=.7f;duration.process(&resetLeft,&resetRight,1);
        check("reprepared neutral immediately preserves bits"+suffix,std::bit_cast<std::uint32_t>(resetLeft)==std::bit_cast<std::uint32_t>(-0.f)&&resetRight==.7f);
    }

    StereoFieldKernel unprepared;float left=1,right=-2;unprepared.process(&left,&right,1);
    check("unprepared kernel clears finite pairs and rejects settings",left==0&&right==0&&!unprepared.isPrepared()&&!unprepared.setSettings({0,0}));
    for(double rate:{0.,22050.,48000.1,352800.1,std::nextafter(384000.,0.),768000.,std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()})
    {
        unprepared.prepare({},48000);check("unsupported sample rate releases prior preparation",!unprepared.prepare({},rate)&&!unprepared.isPrepared());
    }
    for(const float fault:{std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity(),-std::numeric_limits<float>::infinity()})for(bool onLeft:{false,true})
    {
        StereoFieldKernel kernel;kernel.prepare({125,-3},48000);
        left=onLeft?fault:.8f;right=onLeft?.8f:fault;kernel.process(&left,&right,1);
        check("nonfinite in either channel clears the complete pair",left==0&&right==0&&kernel.isPrepared());
        left=.7f;right=-.3f;kernel.process(&left,&right,1);const auto expected=reference(.7f,-.3f,basis({125,-3}));
        StereoFieldKernel fresh;fresh.prepare({125,-3},48000);float freshLeft=.7f,freshRight=-.3f;fresh.process(&freshLeft,&freshRight,1);
        check("finite pair after nonfinite is independent of prior audio",left==freshLeft&&right==freshRight&&std::abs(double(left)-expected[0])<=pcmTolerance&&std::abs(double(right)-expected[1])<=pcmTolerance);
        kernel.reset();left=1;right=0;kernel.process(&left,&right,1);const auto resetExpected=reference(1,0,basis({125,-3}));
        check("reset after nonfinite retains valid static settings",left==resetExpected[0]&&right==resetExpected[1]);
    }

    constexpr std::array<std::uint8_t,12> golden{'S','T','F','1',0,0,0x48,0x43,0,0,0xC0,0xC0};
    std::array<std::uint8_t,12> state{};StereoFieldSettings restored{17,-1};
    check("STF1 is exactly12 little-endian bytes",StereoFieldKernel::stateSize==12&&StereoFieldKernel::encode({200,-6},state)&&state==golden);
    check("golden STF1 decodes exact width and trim",StereoFieldKernel::decode(golden.data(),golden.size(),restored)&&sameSettings(restored,{200,-6}));
    for(const StereoFieldSettings settings:std::array<StereoFieldSettings,5>{{{0,0},{100,-12},{200,-6},{33.25f,-.125f},{-0.f,-0.f}}})
    {
        check("valid STF1 roundtrip preserves exact float bits",StereoFieldKernel::encode(settings,state)&&StereoFieldKernel::decode(state.data(),state.size(),restored)&&sameSettings(restored,settings));
    }
    for(std::size_t size:{std::size_t(0),std::size_t(11),std::size_t(13),std::size_t(4096)})
    {
        restored={27,-2};const auto before=restored;
        check("wrong state length rejects atomically",!StereoFieldKernel::decode(golden.data(),size,restored)&&sameSettings(restored,before));
    }
    restored={27,-2};const auto beforeNull=restored;
    check("null state rejects atomically",!StereoFieldKernel::decode(nullptr,12,restored)&&sameSettings(restored,beforeNull));
    for(std::size_t byte=0;byte<4;++byte)
    {
        auto malformed=golden;malformed[byte]^=1;restored={27,-2};const auto before=restored;
        check("each bad magic byte rejects atomically",!StereoFieldKernel::decode(malformed.data(),12,restored)&&sameSettings(restored,before));
    }
    constexpr std::array<StereoFieldSettings,10> invalid{{{-1,0},{200.01f,0},{100,-12.01f},{100,.01f},
        {std::numeric_limits<float>::quiet_NaN(),0},{std::numeric_limits<float>::infinity(),0},{-std::numeric_limits<float>::infinity(),0},
        {100,std::numeric_limits<float>::quiet_NaN()},{100,std::numeric_limits<float>::infinity()},{100,-std::numeric_limits<float>::infinity()}}};
    for(const auto& settings:invalid)
    {
        auto malformed=golden;writeLE(malformed,4,std::bit_cast<std::uint32_t>(settings.widthPercent));writeLE(malformed,8,std::bit_cast<std::uint32_t>(settings.gainDb));
        restored={27,-2};const auto before=restored;state=golden;
        check("nonfinite or out-of-range state rejects atomically",!StereoFieldKernel::valid(settings)&&!StereoFieldKernel::decode(malformed.data(),12,restored)&&sameSettings(restored,before));
        check("invalid encode preserves prior byte array",!StereoFieldKernel::encode(settings,state)&&state==golden);
        StereoFieldKernel validKernel;validKernel.prepare({200,-6},48000);
        check("invalid live settings reject without changing target",!validKernel.setSettings(settings));
        validKernel.reset();left=1;right=0;validKernel.process(&left,&right,1);const auto expected=reference(1,0,basis({200,-6}));
        check("invalid edit retains original audio coefficients",left==expected[0]&&right==expected[1]);
        check("invalid prepare releases existing preparation",!validKernel.prepare(settings,48000)&&!validKernel.isPrepared());
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));result->setProperty("maximumPcmError",maximumError);
    result->setProperty("claimLimit","Independent normalized M/S PCM and analytic20ms matrix/linear-gain interpolation; six rates, per-frame peak bounds, packet/state/lifecycle checks. No acoustic image quality, DAC/whole-chain ceiling, allocation interception or realtime deadline qualification.");
    return juce::var(result);
}
}
