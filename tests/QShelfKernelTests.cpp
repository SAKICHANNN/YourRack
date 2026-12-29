#include "audio/QShelfKernel.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <limits>
#include <vector>

namespace aura
{
namespace
{
using Stereo=std::array<std::vector<float>,2>;
struct Reference
{
    std::array<double,3> b{1,0,0},a{1,0,0};
    std::array<std::array<double,4>,2> history{};
    bool neutral=false;
    Reference(const QShelfSettings& settings,double rate)
    {
        neutral=settings.gainDb==0; if(neutral) return;
        // Independent bilinear transform of the analogue shelf prototypes,
        // with real Q damping sqrt(A)/Q. No production coefficient calls.
        const double A=std::pow(10.,double(settings.gainDb)/40.),d=std::sqrt(A)/double(settings.q);
        const std::array<double,3> numerator=settings.high ? std::array<double,3>{A*A,A*d,A}
            : std::array<double,3>{A,A*d,A*A};
        const std::array<double,3> denominator=settings.high ? std::array<double,3>{1,d,A}
            : std::array<double,3>{A,d,1};
        const double k=1/std::tan(std::numbers::pi*std::min(double(settings.frequencyHz),.45*rate)/rate);
        const auto transform=[k](const std::array<double,3>& p)
        {
            return std::array<double,3>{p[0]*k*k+p[1]*k+p[2],2*(p[2]-p[0]*k*k),p[0]*k*k-p[1]*k+p[2]};
        };
        b=transform(numerator); a=transform(denominator); const auto a0=a[0];
        for(std::size_t i=0;i<3;++i){b[i]/=a0;a[i]/=a0;}
    }
    double tick(std::size_t channel,double input)
    {
        if(neutral) return input;
        auto& h=history[channel];
        const double output=b[0]*input+b[1]*h[0]+b[2]*h[1]-a[1]*h[2]-a[2]*h[3];
        h={input,h[0],output,h[2]}; return output;
    }
};
Stereo input(std::size_t frames)
{
    Stereo result;for(auto& channel:result) channel.resize(frames);
    for(std::size_t i=0;i<frames;++i)
    {
        result[0][i]=float(.025*std::sin(.017*i+.0000043*i*i)+(i==0?.05:0));
        result[1][i]=-.5f*result[0][i];
        if(i!=0&&i%313==0){result[0][i]=-0.f;result[1][i]=-0.f;}
    }
    return result;
}
void runRange(QShelfKernel& kernel,Stereo& audio,std::size_t first,std::size_t last,bool variable)
{
    constexpr std::array<std::size_t,7> sizes{1,7,127,8192,31,509,17};std::size_t packet=0;
    while(first<last)
    {
        const auto frames=std::min(variable?sizes[packet++%sizes.size()]:last-first,last-first);
        kernel.process(audio[0].data()+first,audio[1].data()+first,frames);first+=frames;
    }
}
void run(QShelfKernel& kernel,Stereo& audio,bool variable=true)
{runRange(kernel,audio,0,audio[0].size(),variable);}
bool sameBits(const Stereo& a,const Stereo& b)
{
    if(a[0].size()!=b[0].size()||a[1].size()!=b[1].size()) return false;
    for(std::size_t channel=0;channel<2;++channel)for(std::size_t i=0;i<a[channel].size();++i)
        if(std::bit_cast<std::uint32_t>(a[channel][i])!=std::bit_cast<std::uint32_t>(b[channel][i]))return false;
    return true;
}
double compare(const Stereo& a,const Stereo& b)
{
    double maximum=0;for(std::size_t channel=0;channel<2;++channel)for(std::size_t i=0;i<a[channel].size();++i)
    {
        if(!std::isfinite(a[channel][i])||!std::isfinite(b[channel][i]))return std::numeric_limits<double>::infinity();
        maximum=std::max(maximum,std::abs(double(a[channel][i])-b[channel][i]));
    }return maximum;
}
Stereo staticReference(const Stereo& source,const QShelfSettings& settings,double rate)
{
    Stereo result=source;Reference oracle(settings,rate);
    for(std::size_t i=0;i<source[0].size();++i)for(std::size_t channel=0;channel<2;++channel)
        result[channel][i]=float(oracle.tick(channel,source[channel][i]));
    return result;
}
void writeLE(std::array<std::uint8_t,QShelfKernel::stateSize>& bytes,std::size_t offset,std::uint32_t value)
{for(unsigned i=0;i<4;++i)bytes[offset+i]=std::uint8_t(value>>(8*i));}
}

juce::var runQShelfKernelTests()
{
    juce::Array<juce::var> cases;int failed=0;double maximumError=0,maximumPole=0,maximumResponseError=0;
    const auto check=[&](const juce::String& name,bool passed)
    {
        auto* item=new juce::DynamicObject();item->setProperty("name",name);item->setProperty("passed",passed);
        cases.add(juce::var(item));failed+=!passed;
    };
    QShelfKernel empty;auto defense=input(17);run(empty,defense);
    check("unprepared stereo output clears",!empty.isPrepared()&&std::all_of(defense[0].begin(),defense[0].end(),[](float v){return v==0;})
        &&std::all_of(defense[1].begin(),defense[1].end(),[](float v){return v==0;}));
    check("live targets require preparation",!empty.setSettings({false,1000,3,1}));
    // Both shelf directions retain the same independent BLT PCM, strict pole
    // stability and edit criteria at the two newly admitted internal rates.
    for(const auto rate:internalProcessingSampleRates)for(const bool high:{false,true})
    {
        const auto label=juce::String(rate)+(high?" high":" low");const auto source=input(8193);
        QShelfKernel neutral;QShelfSettings zero{high,1000,0,.707f};auto unchanged=source;
        check("neutral prepares supported rate "+label,neutral.prepare(zero,rate));run(neutral,unchanged);
        check("cold zero gain exact PCM including signed zero and zero latency "+label,sameBits(source,unchanged));
        for(const float q:{.3f,.707f,1.f,8.f})for(const float gain:{-12.f,12.f})for(const float hz:{20.f,1000.f,20000.f})
        {
            const QShelfSettings settings{high,hz,gain,q};const auto name=label+" Q"+juce::String(q)+" G"+juce::String(gain)+" Fc"+juce::String(hz);
            const auto coefficients=QShelfKernel::coefficients(settings,rate);
            const std::complex<double> discriminant=coefficients.a1*coefficients.a1-4*coefficients.a2;
            const auto root=std::sqrt(discriminant);
            const double radius=std::max(std::abs((-coefficients.a1+root)*.5),std::abs((-coefficients.a1-root)*.5));
            maximumPole=std::max(maximumPole,radius);
            check("finite strictly stable shelf poles "+name,std::isfinite(coefficients.b0)&&std::isfinite(coefficients.b1)&&std::isfinite(coefficients.b2)
                &&std::isfinite(coefficients.a1)&&std::isfinite(coefficients.a2)&&radius<1);
            if(rate==352800||rate==384000)
            {
                // Independently transformed analogue prototype supplies the
                // frequency response oracle, including the near-DC/lowest-Fc
                // case where high-rate coefficient cancellation is greatest.
                const Reference responseOracle(settings,rate);
                const auto response=[&](const std::array<double,3>& b,const std::array<double,3>& a,double hz)
                {
                    const auto z=std::polar(1.,-2*std::numbers::pi*hz/rate);
                    return (b[0]+b[1]*z+b[2]*z*z)/(a[0]+a[1]*z+a[2]*z*z);
                };
                const std::array<double,3> b{coefficients.b0,coefficients.b1,coefficients.b2},a{1,coefficients.a1,coefficients.a2};
                double difference=0;
                for(const double frequency:{0.,double(hz),20000.,.49*rate})
                {
                    const auto actual=response(b,a,frequency),expected=response(responseOracle.b,responseOracle.a,frequency);
                    const double relative=std::abs(actual-expected)/std::max(1.,std::abs(expected));
                    difference=std::max(difference,std::isfinite(relative)?relative:std::numeric_limits<double>::infinity());
                }
                maximumResponseError=std::max(maximumResponseError,difference);
                check("high internal-rate shelf response matches independent analogue BLT "+name,difference<=1e-6);
            }
            QShelfKernel kernel;bool prepared=kernel.prepare(settings,rate);auto pcm=source;run(kernel,pcm);
            const auto expected=staticReference(source,settings,rate);const double difference=compare(pcm,expected);
            maximumError=std::max(maximumError,difference);
            check("actual shelf PCM agrees with independent BLT DF1 oracle "+name,prepared&&difference<=1e-6);
            kernel.reset();auto whole=source;run(kernel,whole,false);
            check("sample packet partition invariance and reset reproducibility "+name,sameBits(pcm,whole));
            bool linked=true;for(std::size_t i=0;i<pcm[0].size();++i)
                linked=linked&&std::abs(double(pcm[1][i])+.5*pcm[0][i])<=1e-7;
            check("identical coefficients preserve stereo proportionality "+name,linked);
        }
        // Low/high Q at one source Fc must materially change the target shape.
        const auto broad=QShelfKernel::coefficients({high,1000,6,.3f},rate);
        const auto resonant=QShelfKernel::coefficients({high,1000,6,8},rate);
        check("Q actually changes shelf damping rather than fixed S alias "+label,std::abs(broad.a2-resonant.a2)>1e-4);

        const std::size_t fade=rate/50u;const auto editSource=input(3*fade+37);
        const QShelfSettings a{high,500,0,.707f},b{high,1000,6,1},c{high,2000,-3,.3f},d{high,6000,-9,8};
        const auto edits=[&](bool variable)
        {
            QShelfKernel kernel;kernel.prepare(a,rate);auto audio=editSource;
            kernel.setSettings(b);runRange(kernel,audio,0,fade/3,variable);
            kernel.setSettings(c);runRange(kernel,audio,fade/3,2*fade/3,variable);
            kernel.setSettings(d);runRange(kernel,audio,2*fade/3,audio[0].size(),variable);return audio;
        };
        const auto edited=edits(true),wholeEdited=edits(false);Stereo editExpected=editSource;
        Reference original(a,rate),firstTarget(b,rate),latestTarget(d,rate);
        for(std::size_t i=0;i<editSource[0].size();++i)for(std::size_t channel=0;channel<2;++channel)
        {
            const double dry=editSource[channel][i];double y;
            if(i<fade)
            {
                const double weight=double(i+1)/fade;y=(1-weight)*original.tick(channel,dry)+weight*firstTarget.tick(channel,dry);
            }
            else if(i<2*fade)
            {
                const double weight=double(i-fade+1)/fade;y=(1-weight)*firstTarget.tick(channel,dry)+weight*latestTarget.tick(channel,dry);
            }
            else y=latestTarget.tick(channel,dry);
            editExpected[channel][i]=float(y);
        }
        const double editDifference=compare(edited,editExpected);maximumError=std::max(maximumError,editDifference);
        check("20ms fixed-bank crossfade queues only latest target "+label,editDifference<=1e-6);
        check("live edit timeline independent of packet boundaries "+label,sameBits(edited,wholeEdited));
        QShelfKernel resetLatest;resetLatest.prepare(a,rate);resetLatest.setSettings(b);auto prefix=input(fade/3);run(resetLatest,prefix);
        resetLatest.setSettings(d);resetLatest.reset();auto resetAudio=source;run(resetLatest,resetAudio);
        check("stopped reset adopts latest pending target with fresh history "+label,compare(resetAudio,staticReference(source,d,rate))<=1e-6);
        QShelfKernel control,invalid;control.prepare(b,rate);invalid.prepare(b,rate);auto controlPrefix=source,invalidPrefix=source;run(control,controlPrefix);run(invalid,invalidPrefix);
        check("invalid live target rejects without changing prior state "+label,!invalid.setSettings({high,19,3,1})
            &&!invalid.setSettings({high,1000,13,1})&&!invalid.setSettings({high,1000,3,0})
            &&!invalid.setSettings({high,1000,3,std::numeric_limits<float>::quiet_NaN()}));
        auto controlTail=source,invalidTail=source;run(control,controlTail);run(invalid,invalidTail);
        check("rejected live targets leave exact processing continuation "+label,sameBits(controlTail,invalidTail));

        const QShelfSettings faultSettings{high,1000,6,1};QShelfKernel fault;fault.prepare(faultSettings,rate);
        auto broken=input(513),brokenSource=broken;broken[0][73]=std::numeric_limits<float>::quiet_NaN();broken[0][129]=std::numeric_limits<float>::infinity();
        broken[0][201]=-std::numeric_limits<float>::infinity();run(fault,broken);
        Reference leftOracle(faultSettings,rate),rightOracle(faultSettings,rate);Stereo finiteExpected=brokenSource;
        for(std::size_t i=0;i<broken[0].size();++i)
        {
            if(i==73||i==129||i==201){leftOracle.history[0]={};finiteExpected[0][i]=0;}
            else finiteExpected[0][i]=float(leftOracle.tick(0,brokenSource[0][i]));
            finiteExpected[1][i]=float(rightOracle.tick(1,brokenSource[1][i]));
        }
        check("nonfinite input zeros and resets only affected channel "+label,compare(broken,finiteExpected)<=1e-6);
        fault.release();check("release ends preparation "+label,!fault.isPrepared());
        fault.prepare(zero,rate);auto cold=source;run(fault,cold);check("reprepare discards old filter and edit histories "+label,sameBits(cold,source));
    }
    {
        QShelfKernel overflow;overflow.prepare({true,20,12,1},48000);
        Stereo audio{{std::vector<float>(129,0),std::vector<float>(129,0)}};audio[0][0]=std::numeric_limits<float>::max();audio[1][0]=.01f;
        const auto clean=staticReference(audio,{true,20,12,1},48000);run(overflow,audio);
        bool safe=true;for(std::size_t i=0;i<audio[0].size();++i)
            safe=safe&&audio[0][i]==0&&std::isfinite(audio[1][i])&&std::abs(double(audio[1][i])-clean[1][i])<=1e-6;
        check("unrepresentable boost output is channel fault recovery not clipping",safe);
    }
    for(const double rate:{12345.,48000.5,352800.5,std::nextafter(384000.,0.),768000.,std::nextafter(44100.,0.),std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()})
    {
        QShelfKernel invalid;invalid.prepare({},48000);check("unsupported exact rate rejects old prepared fallback",!invalid.prepare({},rate)&&!invalid.isPrepared());
        check("invalid coefficient query returns NaN",std::isnan(QShelfKernel::coefficients({},rate).b0));
    }
    std::array<std::uint8_t,QShelfKernel::stateSize> state{};
    const QShelfSettings golden{true,1000,-3,1};check("QSH1 state encode succeeds",QShelfKernel::encodeState(golden,state));
    const std::array<std::uint8_t,QShelfKernel::stateSize> expected{'Q','S','H','1',1,0,0,0,0,0,0x7a,0x44,0,0,0x40,0xc0,0,0,0x80,0x3f};
    check("QSH1 exact twenty-byte LE type and Hz gain Q",state==expected);
    QShelfSettings decoded;check("QSH1 golden state restores exactly",QShelfKernel::decodeState(state.data(),state.size(),decoded)&&decoded==golden);
    for(const QShelfSettings settings:{QShelfSettings{false,20,-12,.3f},QShelfSettings{true,20000,12,8},QShelfSettings{false,1234.5f,-3.25f,.707f}})
    {
        std::array<std::uint8_t,QShelfKernel::stateSize> bytes{};QShelfSettings restored;
        check("state boundaries and fractional binary32 fields exact roundtrip",QShelfKernel::encodeState(settings,bytes)
            &&QShelfKernel::decodeState(bytes.data(),bytes.size(),restored)&&settings==restored);
    }
    for(int variant=0;variant<13;++variant)
    {
        auto malformed=state;
        if(variant==0)malformed[3]='2';
        if(variant==1)writeLE(malformed,4,2);
        if(variant==2)writeLE(malformed,4,0x100);
        if(variant>=3&&variant<=5)writeLE(malformed,8,std::bit_cast<std::uint32_t>(variant==3?19.f:variant==4?20001.f:std::numeric_limits<float>::quiet_NaN()));
        if(variant>=6&&variant<=8)writeLE(malformed,12,std::bit_cast<std::uint32_t>(variant==6?-12.01f:variant==7?12.01f:std::numeric_limits<float>::infinity()));
        if(variant>=9&&variant<=11)writeLE(malformed,16,std::bit_cast<std::uint32_t>(variant==9?.299f:variant==10?8.001f:std::numeric_limits<float>::quiet_NaN()));
        decoded={false,77,2,1.3f};const auto sentinel=decoded;
        check("malformed QSH1 rejects atomically "+juce::String(variant),!QShelfKernel::decodeState(variant==12?nullptr:malformed.data(),malformed.size(),decoded)&&decoded==sentinel);
    }
    for(const std::size_t length:{std::size_t(0),std::size_t(19),std::size_t(21)})
    {decoded=golden;check("state truncation and suffix reject atomically",!QShelfKernel::decodeState(state.data(),length,decoded)&&decoded==golden);}
    auto saved=state;check("bad state encode preserves prior output",!QShelfKernel::encodeState({false,1000,3,0},saved)&&saved==state);
    check("invalid settings reject preparation and coefficient evaluation",!empty.prepare({false,1000,13,1},48000)&&!empty.isPrepared()
        &&std::isnan(QShelfKernel::coefficients({false,1000,3,0},48000).b0));
    for(const bool high:{false,true})for(const bool late:{false,true})
    {
        const QShelfSettings a{high,60,6,4},b{high,3000,-6,1};
        QShelfKernel subject;subject.prepare(a,48000);Reference warm(a,48000),target(b,48000),fresh(a,48000);
        const auto value=[](int n){return float(.025*std::sin(2*std::numbers::pi*60*n/48000));};
        for(int n=0;n<48000;++n)
        {float l=value(n),r=-.5f*l;warm.tick(0,l);warm.tick(1,r);subject.process(&l,&r,1);}
        subject.setSettings(b);const int second=late?1440:960;double difference=0;
        for(int n=0;n<second+960;++n)
        {
            if(n==(late?1440:240))subject.setSettings(a);
            float l=value(48000+n),r=-.5f*l;const std::array<double,2> dry{l,r};
            for(std::size_t ch=0;ch<2;++ch)
            {
                const double old=warm.tick(ch,dry[ch]),next=target.tick(ch,dry[ch]);
                const double returned=late&&n>=second?fresh.tick(ch,dry[ch]):old;
                const double weight=n<960?double(n+1)/960:n>=second?double(n-second+1)/960:0;
                const float expected=float(n<960?(1-weight)*old+weight*next:n<second?next:(1-weight)*next+weight*returned);
                if(ch==0)l=expected;else r=expected;
            }
            float actualL=float(dry[0]),actualR=float(dry[1]);subject.process(&actualL,&actualR,1);
            difference=std::max({difference,std::abs(double(actualL)-l),std::abs(double(actualR)-r)});
        }
        check(juce::String(late?"later return uses cold original shelf ":"queued return preserves continuous original shelf ")+(high?"high":"low"),difference<=1e-6);
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));
    result->setProperty("maximumError",maximumError);result->setProperty("maximumPoleRadius",maximumPole);
    result->setProperty("maximumResponseError",maximumResponseError);
    result->setProperty("claimLimit","Portable real-Q shelf/static and fixed-bank edit PCM/state only; independent analogue-BLT DF1 oracle. Effective Fc caps at0.45Fs. No auto headroom, limiter, listening-quality, source APO runtime, hardware or realtime deadline qualification; no allocation interception.");
    return juce::var(result);
}
}
