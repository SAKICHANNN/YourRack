#include "audio/TruePeakMeter.h"
#if defined(AURA_TRUE_PEAK_TEST_STANDALONE)
#include <iostream>
#else
#include <juce_core/juce_core.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

namespace aura
{
namespace
{
using Stereo=std::array<std::vector<float>,2>;
// Independent mathematical generation, not the production coefficient table.
// Followed by zero-stuffed scalar convolution rather than a polyphase ring.
double referenceI0(double x)
{
    double sum=1,term=1;
    for(int k=1;k<100;++k) { term*=x*x/(4.*k*k);sum+=term;if(term<sum*1e-18) break; }
    return sum;
}
const std::array<double,512>& referenceTaps()
{
    static const auto taps=[]
    {
        std::array<double,512> result{};result[32*8]=1;
        for(int phase=1;phase<8;++phase)
        {
            double sum=0;
            for(int tap=0;tap<64;++tap)
            {
                const double d=tap-32+phase/8.;
                const double value=std::sin(std::numbers::pi*d)/(std::numbers::pi*d)
                    *referenceI0(8.6*std::sqrt(std::max(0.,1-d*d/1024.)))/referenceI0(8.6);
                result[size_t(tap*8+phase)]=value;sum+=value;
            }
            for(int tap=0;tap<64;++tap) result[size_t(tap*8+phase)]/=sum;
        }
        return result;
    }();return taps;
}

std::vector<double> directConvolution(const Stereo& audio)
{
    const auto frames=audio[0].size();
    std::vector<double> maxima(frames,0);
    for(std::size_t channel=0;channel<2;++channel)
    {
        std::vector<double> expanded(frames*8,0);
        for(std::size_t i=0;i<frames;++i)
        {
            expanded[8*i]=audio[channel][i];
            maxima[i]=std::max(maxima[i],std::abs(double(audio[channel][i])));
        }
        for(std::size_t output=0;output<expanded.size();++output)
        {
            double sum=0;
            for(std::size_t tap=output%8;tap<std::min(output+1,referenceTaps().size());tap+=8)
                sum+=referenceTaps()[tap]*expanded[output-tap];
            maxima[output/8]=std::max(maxima[output/8],std::abs(sum));
        }
    }
    return maxima;
}
double rangeMaximum(const std::vector<double>& values,std::size_t first,std::size_t count)
{
    return count==0 ? 0 : *std::max_element(values.begin()+std::ptrdiff_t(first),values.begin()+std::ptrdiff_t(first+count));
}
double rawMaximum(const Stereo& audio)
{
    double result=0;
    for(const auto& channel:audio)for(float sample:channel)result=std::max(result,std::abs(double(sample)));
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
Stereo signal(std::size_t frames)
{
    Stereo audio;
    for(auto& channel:audio)channel.resize(frames);
    std::uint32_t noise=0x937ab61u;
    for(std::size_t i=0;i<frames;++i)
    {
        noise=1664525u*noise+1013904223u;
        audio[0][i]=float(.83*std::sin(.033*double(i))+.2*(double(noise)/4294967295.-.5));
        audio[1][i]=float(.71*std::cos(.157*double(i))-.09*std::sin(.002*double(i*i)));
        if(i%113==0)audio[0][i]=(i%226==0?2.5f:-3.f);
        if(i%79==0)audio[1][i]=-0.f;
    }
    return audio;
}
void addTail(Stereo& audio)
{for(auto& channel:audio)channel.insert(channel.end(),64,0);}
Stereo tone(double rate,int divisor,double phaseDegrees,double amplitude)
{
    // EBU Tech 3341 tests 15-19: relative-frequency tones with 10 ms linear
    // fades. Repeating these relative tones at the other product rates is a
    // useful estimator regression, not additional EBU certification.
    const auto frames=std::size_t(std::ceil(rate*.06));
    const auto fade=std::size_t(std::ceil(rate*.01));
    Stereo audio;for(auto& channel:audio)channel.resize(frames);
    for(std::size_t i=0;i<frames;++i)
    {
        const double envelope=std::min({1.,double(i)/double(fade),double(frames-1-i)/double(fade)});
        const double value=amplitude*envelope*std::sin(2*std::numbers::pi*double(i)/double(divisor)+phaseDegrees*std::numbers::pi/180);
        audio[0][i]=audio[1][i]=float(value);
    }
    addTail(audio);return audio;
}
struct TruePeakChecks
{
    struct Case { std::string name; bool passed; };
    std::vector<Case> cases;
    int failed = 0;
    double maximumRelativeError = 0;
    double minimumToneError = std::numeric_limits<double>::infinity();
    double maximumToneError = -std::numeric_limits<double>::infinity();
};

TruePeakChecks runChecks()
{
    TruePeakChecks results;
    auto& maximumRelativeError = results.maximumRelativeError;
    const auto check=[&](const std::string& name,bool passed)
    {
        results.cases.push_back({name, passed});
        results.failed += !passed;
    };
    const auto close=[&](double actual,double expected)
    {
        const auto error=std::abs(actual-expected)/std::max(1.,std::abs(expected));
        maximumRelativeError=std::max(maximumRelativeError,error);
        return std::isfinite(actual)&&error<=64*std::numeric_limits<double>::epsilon();
    };
    TruePeakMeter empty;
    check("new meter is valid and empty",empty.valid()&&empty.maximum()==0);
    check("zero-count accepts null pointers without changing state",empty.process(nullptr,nullptr,0)==0&&empty.valid()&&empty.maximum()==0);

    auto audio=signal(4099);addTail(audio);const auto original=audio;
    const auto oracle=directConvolution(audio);
    TruePeakMeter whole;
    const auto expected=rangeMaximum(oracle,0,oracle.size());
    check("whole packet agrees with independent zero-stuffed FIR",close(whole.process(audio[0].data(),audio[1].data(),audio[0].size()),expected));
    check("held maximum includes raw sample peaks",whole.maximum()>=rawMaximum(audio)&&close(whole.maximum(),expected));
    check("processing never changes input PCM including signed zero",sameBits(audio,original));
    constexpr std::array<std::size_t,9> packets{1,2,11,12,13,31,127,509,8192};
    for(std::size_t offset=0;offset<packets.size();++offset)
    {
        TruePeakMeter split;std::size_t first=0,packet=offset;double held=0;bool passed=true;
        while(first<audio[0].size())
        {
            const auto count=std::min(packets[packet++%packets.size()],audio[0].size()-first);
            const auto block=rangeMaximum(oracle,first,count);held=std::max(held,block);
            passed=close(split.process(audio[0].data()+first,audio[1].data()+first,count),block)&&passed;
            passed=close(split.maximum(),held)&&passed;
            const auto before=split.maximum();
            passed=split.process(nullptr,nullptr,0)==0&&split.maximum()==before&&split.valid()&&passed;
            first+=count;
        }
        check("irregular packets preserve every block and cumulative maximum "+std::to_string(offset),passed&&close(split.maximum(),whole.maximum()));
    }
    whole.reset();
    check("reset clears history and held maximum",whole.valid()&&whole.maximum()==0&&close(whole.process(audio[0].data(),audio[1].data(),audio[0].size()),expected));

    Stereo ending{{{1,1},{0,0}}};TruePeakMeter tail;
    const auto initial=tail.process(ending[0].data(),ending[1].data(),2);
    std::array<float,64> zeros{};
    const auto tailBlock=tail.process(zeros.data(),zeros.data(),zeros.size());
    addTail(ending);const auto tailOracle=directConvolution(ending);
    check("isolated two-sample signal has a later interpolation peak",initial==1&&tailBlock>1&&close(tail.maximum(),rangeMaximum(tailOracle,0,tailOracle.size())));
    check("sixty-four zero frames exhaust the FIR history",tail.process(zeros.data(),zeros.data(),zeros.size())==0&&tail.maximum()>1);
    Stereo resumed{{std::vector<float>(777, -0.0f), std::vector<float>(777, 0.0f)}};
    resumed[0][693] = 0.25f;
    resumed[1][697] = -0.75f;
    const auto resumedOracle = directConvolution(resumed);
    const auto heldBeforeIdle = tail.maximum();
    check("settled silent packet preserves the existing peak hold",
        tail.process(resumed[0].data(), resumed[1].data(), 513) == 0 && tail.maximum() == heldBeforeIdle);
    tail.clearHold();
    check("first signal after an irregular silent prefix retains the full FIR response",
        close(tail.process(resumed[0].data() + 513, resumed[1].data() + 513, 264),
            rangeMaximum(resumedOracle, 513, 264)) && tail.valid());
    tail.reset();check("silence after reset has exactly zero readings",tail.process(zeros.data(),zeros.data(),zeros.size())==0&&tail.maximum()==0);

    TruePeakMeter integerPhase;float impulse=1,silence=0;
    integerPhase.process(&impulse,&silence,1);
    std::array<float,31> beforeInteger{};
    integerPhase.process(beforeInteger.data(),beforeInteger.data(),beforeInteger.size());integerPhase.clearHold();
    check("one-frame block includes its delayed integer interpolation phase",integerPhase.process(&silence,&silence,1)==1 && integerPhase.maximum()==1);
    Stereo dc;for(auto& channel:dc)channel.assign(64,1.f);TruePeakMeter constant;
    check("DC uses table gain without a spurious factor of four",constant.process(dc[0].data(),dc[1].data(),dc[0].size())>=1&&constant.maximum()<1.25);
    Stereo extreme{{std::vector<float>(20,std::numeric_limits<float>::max()),std::vector<float>(20,-std::numeric_limits<float>::max())}};
    TruePeakMeter large;const auto extremeReference=directConvolution(extreme);
    check("finite float extrema remain finite and are never limited",large.valid()&&close(large.process(extreme[0].data(),extreme[1].data(),20),rangeMaximum(extremeReference,0,20))&&large.maximum()>=double(std::numeric_limits<float>::max()));

    for(const float fault:{std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity(),-std::numeric_limits<float>::infinity()})
    {
        TruePeakMeter invalid,rightOnly;auto affected=signal(33);const auto saved=affected;
        std::vector<float> zero(affected[0].size(),0);
        invalid.process(affected[0].data(),affected[1].data(),affected[0].size());
        rightOnly.process(zero.data(),affected[1].data(),affected[1].size());
        float finite=.9f;
        const auto actual=invalid.process(&fault,&finite,1);const float silent=0;
        const auto unaffected=rightOnly.process(&silent,&finite,1);
        check("nonfinite clears affected channel while preserving other channel",!invalid.valid()&&std::isfinite(actual)&&actual==unaffected&&sameBits(affected,saved));
        const auto held=invalid.maximum();
        check("invalid status latches through empty and finite packets",invalid.process(nullptr,nullptr,0)==0&&!invalid.valid()&&invalid.maximum()==held&&std::isfinite(invalid.process(zeros.data(),zeros.data(),12))&&!invalid.valid());
        invalid.reset();check("reset recovers a nonfinite fault without old history",invalid.valid()&&invalid.maximum()==0&&invalid.process(zeros.data(),zeros.data(),12)==0);
    }
    TruePeakMeter bothInvalid;float nan=std::numeric_limits<float>::quiet_NaN();
    check("two invalid channels produce bounded zero analysis",bothInvalid.process(&nan,&nan,1)==0&&!bothInvalid.valid()&&bothInvalid.maximum()==0);

    Stereo sparse;for(auto& channel:sparse)channel.assign(321,0.f);
    sparse[0][0]=.8f;sparse[0][65]=-.6f;sparse[0][193]=.9f;
    sparse[1][63]=-.7f;sparse[1][128]=.5f;sparse[1][256]=-.8f;
    const auto sparseReference=directConvolution(sparse);TruePeakMeter sparseMeter;
    bool sparseExact=true;double sparseHeld=0;
    for(std::size_t frame=0;frame<sparse[0].size();++frame)
    {
        if(frame%63==0){sparseMeter.clearHold();sparseHeld=0;}
        sparseHeld=std::max(sparseHeld,sparseReference[frame]);
        const auto value=sparseMeter.process(&sparse[0][frame],&sparse[1][frame],1);
        sparseExact=sparseExact&&close(value,sparseReference[frame])&&close(sparseMeter.maximum(),sparseHeld);
    }
    check("sparse independent channel onsets retain every FIR tail through exact-zero history",sparseExact&&sparseMeter.valid());

    constexpr std::array<double,8> rates{44100,48000,88200,96000,176400,192000,352800,384000};
    struct ToneCase{int number,divisor;double phase,amplitude,expectedDb;};
    constexpr std::array<ToneCase,5> tones{{{15,4,0,.5,-6},{16,4,45,.5,-6},{17,6,60,.5,-6},{18,8,67.5,.5,-6},{19,4,45,1.41,3}}};
    for(double rate:rates)
    {
        for(const auto& specification:tones)
        {
            const auto samples=tone(rate,specification.divisor,specification.phase,specification.amplitude);
            const auto reference=directConvolution(samples);TruePeakMeter meter;
            const auto peak=meter.process(samples[0].data(),samples[1].data(),samples[0].size());
            const auto db=20*std::log10(peak),error=db-specification.expectedDb;
            results.minimumToneError=std::min(results.minimumToneError,error);
            results.maximumToneError=std::max(results.maximumToneError,error);
            check("EBU steady-tone case "+std::to_string(specification.number)+" relative frequency at "+std::to_string(int(rate)),error>=-.4&&error<=.2&&close(peak,rangeMaximum(reference,0,reference.size()))&&meter.valid());
        }
        const auto intersample=tone(rate,4,45,1.2);TruePeakMeter over;
        const auto estimate=over.process(intersample[0].data(),intersample[1].data(),intersample[0].size());
        check("sub-full-scale samples can have estimated peaks above unity at "+std::to_string(int(rate)),rawMaximum(intersample)<1&&estimate>1&&over.maximum()==estimate);
    }
    return results;
}
}

#if !defined(AURA_TRUE_PEAK_TEST_STANDALONE)
juce::var runTruePeakMeterTests()
{
    const auto checks = runChecks();
    juce::Array<juce::var> cases;
    for (const auto& test : checks.cases)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty("name", juce::String(test.name));
        item->setProperty("passed", test.passed);
        cases.add(juce::var(item));
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",checks.failed);result->setProperty("cases",juce::var(cases));
    result->setProperty("maximumRelativeError",checks.maximumRelativeError);result->setProperty("minimumSteadyToneErrorDb",checks.minimumToneError);result->setProperty("maximumSteadyToneErrorDb",checks.maximumToneError);
    result->setProperty("claimLimit","Eightfold64-tap finite sinc/Kaiser estimate with raw-sample floor; independent generated zero-stuffed convolution and EBU 15-19 relative-tone regressions only. Near-Nyquist under-read remains. Official filtered-transient cases20-23, all-frequency errors, full EBU compliance, downstream/DAC peaks, ceiling guarantees, realtime deadline and allocation interception are not qualified.");
    return juce::var(result);
}
#endif
}

#if defined(AURA_TRUE_PEAK_TEST_STANDALONE)
int main()
{
    const auto checks = aura::runChecks();
    for (const auto& test : checks.cases)
        if (!test.passed)
            std::cerr << "FAIL: " << test.name << '\n';
    std::cout << checks.cases.size() << " checks, " << checks.failed
              << " failed, maximum normalized PCM peak error " << checks.maximumRelativeError << '\n';
    return checks.failed == 0 ? 0 : 1;
}
#endif
