#include "audio/MatrixIrProcessor.h"
#include "audio/IrResampler.h"
#include "audio/SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <vector>

namespace aura {
namespace {
IrAsset makeAsset(size_t n,uint32_t rate){
    IrAsset a;a.sourceRate=rate;a.metadata={"synthetic original","source intentionally unavailable","test data"};
    for(size_t p=0;p<4;++p){a.matrix[p].resize(n);for(size_t i=0;i<n;++i)a.matrix[p][i]=float((p%2?-1:1)*.01*(p+1)*std::cos(double(i)*.39)/(i+1));}
    a.matrix[1][0]=-0.f;return a;
}
size_t expectedD(uint32_t s,uint32_t d){if(s==d)return 0;uint64_t p=d/std::gcd(s,d),q=s/std::gcd(s,d);auto r=(2560*std::max(p,q)+19*p-1)/(19*p);return size_t((r*p+q-1)/q);}

using StereoPcm = std::array<std::vector<float>, 2>;
StereoPcm renderHeadroomBlocks(MatrixIrProcessor& processor, const StereoPcm& input,
                              std::span<const std::size_t> sizes, juce::MidiBuffer& midi)
{
    StereoPcm output; for (auto& channel : output) channel.resize(input[0].size());
    std::size_t offset = 0, block = 0;
    while (offset < input[0].size())
    {
        const auto count = std::min(sizes[block++ % sizes.size()], input[0].size() - offset);
        juce::AudioBuffer<float> buffer(2, int(count));
        for (int channel = 0; channel < 2; ++channel)
            std::copy_n(input[std::size_t(channel)].data() + offset, count, buffer.getWritePointer(channel));
        processor.processBlock(buffer, midi);
        for (int channel = 0; channel < 2; ++channel)
            std::copy_n(buffer.getReadPointer(channel), count, output[std::size_t(channel)].data() + offset);
        offset += count;
    }
    return output;
}

void stateFloat(juce::MemoryBlock& block, std::size_t offset, float value)
{
    const auto word = std::bit_cast<std::uint32_t>(value);
    for (unsigned byte = 0; byte < 4; ++byte)
        static_cast<std::uint8_t*>(block.getData())[offset + byte] = std::uint8_t(word >> (byte * 8));
}
}
juce::var runMatrixIrProcessorTests(){
    juce::Array<juce::var> cases;int failed=0;
    auto check=[&](const juce::String& name,bool ok){auto* item=new juce::DynamicObject();item->setProperty("name",name);item->setProperty("passed",ok);cases.add(juce::var(item));failed+=!ok;};
    MatrixIrProcessor empty;juce::MemoryBlock capture;empty.getStateInformation(capture);
    check("unconfigured fresh capture fails empty",!empty.isConfigured()&&!empty.stateSaveSucceeded()&&capture.getSize()==0);
    empty.prepareToPlay(48000,256);check("unconfigured preparation explicitly fails",!empty.isPrepared()&&!empty.lastError().empty()&&empty.getLatencySamples()==0);
    juce::AudioBuffer<float> defense(2,31);for(int c=0;c<2;++c)std::fill_n(defense.getWritePointer(c),31,1.f);juce::MidiBuffer midi;
    empty.processBlock(defense,midi);check("unconfigured block clears defensively",defense.getMagnitude(0,31)==0);
    double worst=0,worstRms=0;
    // Six original-asset rates and eight engine rates: 352.8/384 kHz are
    // internal derivatives, retaining existing PCM, PDC and state criteria.
    for(uint32_t source:audioSampleRates)for(uint32_t engine:internalProcessingSampleRates)for(size_t length:{size_t(1),size_t(13),size_t(513)}){
        const auto asset=makeAsset(length,source);MatrixIrProcessor processor;std::string error;
        const auto label=juce::String(source)+"/"+juce::String(engine)+"/"+juce::String(int(length));
        check("set original "+label,processor.setOriginalAsset(asset,error)&&error.empty()&&processor.isConfigured()&&!processor.isPrepared());
        juce::MemoryBlock before;processor.getStateInformation(before);check("fresh original capture "+label,processor.stateSaveSucceeded()&&before.getSize()>0);
        processor.prepareToPlay(engine,256);IrResampler::Result derived;
        const bool converted=IrResampler::convert(asset.matrix,source,engine,derived,error);
        check("rate metadata and compensation "+label,converted&&processor.isPrepared()&&processor.getLatencySamples()==int(256+expectedD(source,engine)));
        if(!converted||!processor.isPrepared())continue;
        const size_t total=derived.matrix[0].size()+256+83;
        check("complete response support distinct from PDC "+label,processor.requiredHistorySamples()==256+derived.matrix[0].size()-1
            &&std::abs(processor.getTailLengthSeconds()-double(processor.requiredHistorySamples())/engine)<1e-12);
        std::vector<float> left(total),right(total),yl(total),yr(total);
        for(size_t i=0;i<83;++i){left[i]=float(.2*std::sin(.2*i)+.03);right[i]=float(.15*std::cos(.3*i)-.01);}
        auto render=[&]{size_t pos=0,block=0;const size_t sizes[]={1,17,256,7,512,31};
            while(pos<total){const auto count=std::min(sizes[block++%6],total-pos);juce::AudioBuffer<float> audio(2,int(count));
                std::copy_n(left.data()+pos,count,audio.getWritePointer(0));std::copy_n(right.data()+pos,count,audio.getWritePointer(1));
                processor.processBlock(audio,midi);std::copy_n(audio.getReadPointer(0),count,yl.data()+pos);std::copy_n(audio.getReadPointer(1),count,yr.data()+pos);pos+=count;}};
        render();double peak=0,square=0;bool finite=true;
        // Independent direct four-path convolution of the already-qualified SRC
        // output. Cross-rate checks qualify wiring, not another SRC frequency proof.
        for(size_t j=0;j<total;++j){double el=0,er=0;if(j>=256){const auto time=j-256;
                for(size_t k=0;k<derived.matrix[0].size()&&k<=time;++k){el+=double(derived.matrix[0][k])*left[time-k]+double(derived.matrix[1][k])*right[time-k];er+=double(derived.matrix[2][k])*left[time-k]+double(derived.matrix[3][k])*right[time-k];}}
            finite&=std::isfinite(yl[j])&&std::isfinite(yr[j]);const auto dl=double(yl[j])-el,dr=double(yr[j])-er;peak=std::max({peak,std::abs(dl),std::abs(dr)});square+=dl*dl+dr*dr;}
        const double rms=std::sqrt(square/(2*total));worst=std::max(worst,peak);worstRms=std::max(worstRms,rms);
        check("variable stereo PCM direct reference "+label,finite&&peak<=1e-5&&rms<=1e-6);
        const auto originalL=yl,originalR=yr;processor.reset();render();check("quiescent reset reproducible "+label,yl==originalL&&yr==originalR);
        juce::MemoryBlock after;processor.getStateInformation(after);check("derived rate never replaces original state "+label,processor.stateSaveSucceeded()&&before==after);
        processor.releaseResources();check("release retains original but clears prepared "+label,processor.isConfigured()&&!processor.isPrepared()&&processor.getLatencySamples()==0);
        processor.prepareToPlay(engine,17);render();check("reprepare matches fresh rendering "+label,processor.isPrepared()&&yl==originalL&&yr==originalR);
        MatrixIrProcessor restored;restored.setStateInformation(before.getData(),int(before.getSize()));juce::MemoryBlock roundtrip;restored.getStateInformation(roundtrip);
        check("fresh restore exact original AIR "+label,restored.stateWasAccepted()&&restored.isConfigured()&&!restored.isPrepared()&&restored.stateSaveSucceeded()&&roundtrip==before);
        restored.prepareToPlay(engine,256);
        check("fresh restore prepares original rate with expected PDC "+label,restored.isPrepared()&&restored.originalAsset().sourceRate==source&&restored.getLatencySamples()==int(256+expectedD(source,engine))&&restored.requiredHistorySamples()==processor.requiredHistorySamples());
        const auto fullHistory=processor.preparedInputHistorySamples();
        for(float mix:{0.0f,37.5f}){
            check("bounded mix target "+label,processor.setParameterPlain("mix",mix));processor.reset();render();
            double mixedPeak=0;bool mixedFinite=true;const size_t dryLatency=256+expectedD(source,engine);
            for(size_t c=0;c<2;++c)for(size_t j=0;j<total;++j){
                const auto& sourcePcm=c==0?left:right;const auto& wetPcm=c==0?originalL:originalR;const auto& output=c==0?yl:yr;
                const float dry=j>=dryLatency?sourcePcm[j-dryLatency]:0.f;
                const double expected=double(mix/100.f)*wetPcm[j]+(1.-double(mix/100.f))*dry;
                mixedFinite&=std::isfinite(output[j]);mixedPeak=std::max(mixedPeak,std::abs(double(output[j])-expected));
            }
            check("PDC aligned dry and linear mixed PCM "+label+" mix"+juce::String(mix),mixedFinite&&mixedPeak<=1e-6
                &&processor.getLatencySamples()==int(dryLatency)&&processor.preparedInputHistorySamples()==fullHistory);
        }
        processor.setParameterPlain("mix",100);processor.reset();render();
        check("return full wet exact established PCM "+label,yl==originalL&&yr==originalR);
    }
    // A new high-rate engine must emit the complete sparse four-path impulse,
    // retaining authored propagation inside the derivative instead of PDC.
    for(uint32_t source:audioSampleRates)for(uint32_t engine:{352800u,384000u}){
        auto impulseAsset=makeAsset(17,source);for(auto& path:impulseAsset.matrix)std::fill(path.begin(),path.end(),0.f);
        impulseAsset.matrix[0][3]=.5f;impulseAsset.matrix[1][7]=.25f;impulseAsset.matrix[2][5]=-.125f;impulseAsset.matrix[3][11]=.75f;
        // The existing suite already has several processors with large fixed
        // scratch buffers. Keep this additional offline fixture off the stack.
        auto highRateOwner=std::make_unique<MatrixIrProcessor>();auto& highRate=*highRateOwner;
        std::string impulseError;IrResampler::Result derived;
        const auto label=juce::String(source)+"/"+juce::String(engine);
        const bool installed=highRate.setOriginalAsset(impulseAsset,impulseError);
        juce::MemoryBlock before;highRate.getStateInformation(before);highRate.prepareToPlay(engine,17);
        const bool converted=IrResampler::convert(impulseAsset.matrix,source,engine,derived,impulseError);
        check("internal derivative impulse metadata and analytic PDC "+label,installed&&converted&&highRate.isPrepared()
            &&derived.sampleRate==engine&&highRate.getLatencySamples()==int(256+expectedD(source,engine)));
        if(!converted||!highRate.isPrepared())continue;
        const int frames=int(256+derived.matrix[0].size()+3);juce::AudioBuffer<float> impulse(2,frames);impulse.clear();
        impulse.setSample(0,0,1);impulse.setSample(1,2,-.5f);highRate.processBlock(impulse,midi);
        double difference=0;
        for(int frame=0;frame<frames;++frame)for(size_t channel=0;channel<2;++channel){
            double expected=0;const auto wetTime=frame-256;
            if(wetTime>=0&&size_t(wetTime)<derived.matrix[0].size())expected+=derived.matrix[2*channel][size_t(wetTime)];
            if(wetTime>=2&&size_t(wetTime-2)<derived.matrix[0].size())expected-=.5*derived.matrix[2*channel+1][size_t(wetTime-2)];
            const double actual=impulse.getSample(int(channel),frame);
            difference=std::max(difference,std::isfinite(actual)?std::abs(actual-expected):std::numeric_limits<double>::infinity());
        }
        check("complete internal derivative four-path impulse emitted "+label,difference<=1e-5
            &&highRate.requiredHistorySamples()==256+derived.matrix[0].size()-1);
        juce::MemoryBlock after;highRate.getStateInformation(after);
        check("high internal-rate impulse preserves original AIR1 "+label,highRate.stateSaveSucceeded()&&after==before
            &&highRate.originalAsset().sourceRate==source);
    }
    auto asset=makeAsset(4096,48000);for(auto& path:asset.matrix){std::fill(path.begin(),path.end(),0.f);path[1000]=.25f;}
    MatrixIrProcessor p;std::string error;check("leading silence original install",p.setOriginalAsset(asset,error));p.prepareToPlay(48000,256);
    check("IR propagation excluded PDC",p.isPrepared()&&p.getLatencySamples()==256&&p.requiredHistorySamples()==4351);
    juce::AudioBuffer<float> mono(1,17);std::fill_n(mono.getWritePointer(0),17,1.f);p.processBlock(mono,midi);
    check("unsupported channel shape clears defensively",mono.getMagnitude(0,17)==0);
    p.reset();juce::AudioBuffer<float> largeBlock(2,16001);largeBlock.clear();largeBlock.setSample(0,0,1);p.processBlock(largeBlock,midi);
    bool exact=true;for(int j=0;j<16001;++j)for(int c=0;c<2;++c)exact&=std::isfinite(largeBlock.getSample(c,j))&&std::abs(largeBlock.getSample(c,j)-(j==1256?.25f:0.f))<=1e-6f;
    check("process larger than prepare hint preserves finite response",exact);
    p.setParameterPlain("mix",0);p.reset();largeBlock.clear();largeBlock.setSample(0,0,1);p.processBlock(largeBlock,midi);
    exact=true;for(int j=0;j<16001;++j)for(int c=0;c<2;++c)exact&=largeBlock.getSample(c,j)==(c==0&&j==256?1.f:0.f);
    check("oversize dry callback chunks exclude authored propagation",exact);p.setParameterPlain("mix",100);p.reset();
    juce::MemoryBlock valid;p.getStateInformation(valid);
    check("original asset replacement may alias owned source",p.setOriginalAsset(p.originalAsset(),error)&&p.isConfigured()&&!p.isPrepared());
    p.getStateInformation(capture);check("aliased replacement retains exact AIR",p.stateSaveSucceeded()&&capture==valid);p.prepareToPlay(48000,256);
    juce::MemoryBlock unchanged;
    for(uint32_t internalRate:{352801u,384001u}){auto bad=asset;bad.sourceRate=internalRate;
        check("off-nominal rate cannot become authored replacement "+juce::String(internalRate),!p.setOriginalAsset(bad,error)&&p.isConfigured()&&p.isPrepared());
        p.getStateInformation(unchanged);check("failed off-nominal-rate replacement exact original remains",unchanged==valid&&p.stateSaveSucceeded());}
    for(unsigned variant=0;variant<5;++variant){p.setStateInformation(valid.getData(),int(valid.getSize()));p.prepareToPlay(48000,256);auto corrupt=valid;
        if(variant==0)corrupt.reset();
        if(variant==1)corrupt.setSize(corrupt.getSize()-1);
        if(variant==2)static_cast<uint8_t*>(corrupt.getData())[3]='2';
        if(variant==3)static_cast<uint8_t*>(corrupt.getData())[16]^=1;
        if(variant==4)corrupt.append("x",1);
        p.setStateInformation(corrupt.getData(),int(corrupt.getSize()));p.prepareToPlay(48000,256);p.getStateInformation(capture);
        check("bad restore discards previous-ready fallback "+juce::String(int(variant)),!p.stateWasAccepted()&&!p.isConfigured()&&!p.isPrepared()&&!p.stateSaveSucceeded()&&capture.getSize()==0&&p.getLatencySamples()==0);
    }
    for(double rate:{12345.,768000.,352800.5,std::nextafter(384000.,0.),48000.5,std::nextafter(192000.,0.),std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()}){p.setStateInformation(valid.getData(),int(valid.getSize()));p.prepareToPlay(rate,256);check("unsupported engine rate rejects without changing original",!p.isPrepared()&&p.isConfigured()&&p.getLatencySamples()==0&&!p.lastError().empty());}
    for(int frames:{0,-1,8193}){p.setStateInformation(valid.getData(),int(valid.getSize()));p.prepareToPlay(48000,frames);check("invalid maximum block rejected",!p.isPrepared()&&p.isConfigured()&&p.getLatencySamples()==0);}
    asset=makeAsset(131072,44100);check("maximum valid original install",p.setOriginalAsset(asset,error));p.getStateInformation(valid);p.prepareToPlay(44100,256);check("maximum same-rate preparation",p.isPrepared());
    for(uint32_t engine:{48000u,88200u,96000u,176400u,192000u,352800u,384000u}){p.prepareToPlay(engine,256);const auto prepareError=p.lastError();p.getStateInformation(unchanged);
        check("derived over-limit fails explicitly original preserved "+juce::String(engine),!p.isPrepared()&&p.isConfigured()&&p.getLatencySamples()==0&&!prepareError.empty()&&p.stateSaveSucceeded()&&unchanged==valid);}
    asset=makeAsset(131072,192000);check("maximum high rate original install",p.setOriginalAsset(asset,error));p.getStateInformation(valid);p.prepareToPlay(192000,256);
    check("maximum high rate same-rate preparation",p.isPrepared()&&p.getLatencySamples()==256&&p.requiredHistorySamples()==131327);
    p.prepareToPlay(44100,256);p.getStateInformation(unchanged);
    check("maximum high rate downsample remains bounded original preserved",p.isPrepared()&&p.getLatencySamples()==int(256+expectedD(192000,44100))&&p.requiredHistorySamples()<=256+MatrixConvolver::maxIrSamples-1&&p.stateSaveSucceeded()&&unchanged==valid);
    for(uint32_t rate:audioSampleRates){
        IrAsset gain;gain.sourceRate=rate;for(auto& path:gain.matrix)path.assign(1,0.f);gain.matrix[0][0]=gain.matrix[3][0]=.25f;
        MatrixIrProcessor ramp;check("ramp asset installs",ramp.setOriginalAsset(gain,error));ramp.prepareToPlay(rate,17);
        juce::AudioBuffer<float> prime(2,1024);for(int c=0;c<2;++c)std::fill_n(prime.getWritePointer(c),1024,1.f);ramp.processBlock(prime,midi);
        const int rampFrames=int(std::floor(rate*.02));ramp.setParameterPlain("mix",0);
        bool linear=true;int at=0,chunk=0;const int chunks[]={1,7,127,256,31};
        juce::MemoryBlock midRamp;
        while(at<rampFrames+97){const int count=std::min(chunks[chunk++%5],rampFrames+97-at);juce::AudioBuffer<float> block(2,count);
            for(int c=0;c<2;++c)std::fill_n(block.getWritePointer(c),count,1.f);ramp.processBlock(block,midi);
            for(int j=0;j<count;++j){const double wet=std::max(0.,1.-double(at+j+1)/rampFrames);const double expected=1.-.75*wet;
                for(int c=0;c<2;++c)linear&=std::abs(double(block.getSample(c,j))-expected)<5e-5;}
            at+=count;if(chunk==2)ramp.getStateInformation(midRamp);
        }
        check("20ms sample ramp independent of callback partition "+juce::String(rate),linear&&ramp.wetMixPercent()==0);
        juce::MemoryBlock afterRamp;ramp.getStateInformation(afterRamp);
        check("capture during ramp stores target without transient smoother "+juce::String(rate),midRamp==afterRamp&&ramp.stateSaveSucceeded());
        MatrixIrProcessor restored;restored.setStateInformation(midRamp.getData(),int(midRamp.getSize()));restored.prepareToPlay(rate,256);
        juce::AudioBuffer<float> restarted(2,513);for(int c=0;c<2;++c)std::fill_n(restarted.getWritePointer(c),513,1.f);restored.processBlock(restarted,midi);
        bool startsDry=true;for(int c=0;c<2;++c)for(int j=0;j<513;++j)startsDry&=restarted.getSample(c,j)==(j<256?0.f:1.f);
        check("restored target starts settled after PDC "+juce::String(rate),restored.stateWasAccepted()&&restored.wetMixPercent()==0&&startsDry);
        ramp.reset();juce::AudioBuffer<float> resetBlock(2,513);for(int c=0;c<2;++c)std::fill_n(resetBlock.getWritePointer(c),513,1.f);ramp.processBlock(resetBlock,midi);
        check("reset clears dry history and snaps to target "+juce::String(rate),resetBlock==restarted);
    }
    {
        IrAsset echo;echo.sourceRate=48000;for(auto& path:echo.matrix)path.assign(4001,0.f);echo.matrix[0][4000]=.5f;
        MatrixIrProcessor continuous;continuous.setOriginalAsset(echo,error);continuous.setParameterPlain("mix",0);continuous.prepareToPlay(48000,256);
        juce::AudioBuffer<float> first(2,2000);first.clear();first.setSample(0,0,1);continuous.processBlock(first,midi);
        continuous.setParameterPlain("mix",100);juce::AudioBuffer<float> tail(2,3000);tail.clear();continuous.processBlock(tail,midi);
        bool maintained=true;for(int c=0;c<2;++c)for(int j=0;j<3000;++j)maintained&=std::abs(tail.getSample(c,j)-(c==0&&j==2256?.5f:0.f))<=1e-6f;
        check("dry target retains complete wet convolution history",maintained&&continuous.requiredHistorySamples()==4256);
        continuous.reset();juce::AudioBuffer<float> capturedTail(2,3000);capturedTail.clear();continuous.processBlock(capturedTail,midi);
        check("reset clears convolution and dry histories together",capturedTail.getMagnitude(0,3000)==0);
    }
    {
        const auto stateAsset=makeAsset(17,44100);MatrixIrProcessor state;state.setOriginalAsset(stateAsset,error);
        std::vector<std::uint8_t> originalBytes;IrAssetCodec::encode(stateAsset,originalBytes,error);juce::MemoryBlock originalState(originalBytes.data(),originalBytes.size());
        state.getStateInformation(capture);check("default wet exact independent AIR1 encoding",state.wetMixPercent()==100&&capture==originalState);
        check("mix parameter rejects nonfinite bounds and unknown ID",!state.setParameterPlain("unknown",30)&&!state.setParameterPlain("mix",-1)&&!state.setParameterPlain("mix",101)
            &&!state.setParameterPlain("mix",std::numeric_limits<float>::quiet_NaN())&&!state.setParameterPlain("mix",std::numeric_limits<float>::infinity())&&state.wetMixPercent()==100);
        state.setParameterPlain("mix",37.5f);state.getStateInformation(valid);
        check("nondefault MIR1 bounded embedded original AIR1",state.stateSaveSucceeded()&&valid.getSize()==originalState.getSize()+8&&valid.getSize()<=IrAssetCodec::maxBytes
            &&std::memcmp(valid.getData(),"MIR1",4)==0&&std::memcmp(static_cast<const uint8_t*>(valid.getData())+8,originalState.getData(),originalState.getSize())==0);
        MatrixIrProcessor restored;restored.setStateInformation(valid.getData(),int(valid.getSize()));restored.getStateInformation(unchanged);
        check("nondefault MIR1 exact roundtrip",restored.stateWasAccepted()&&restored.wetMixPercent()==37.5f&&unchanged==valid);
        restored.prepareToPlay(192000,256);restored.getStateInformation(unchanged);
        check("derived engine never changes MIR1 original asset or target",restored.isPrepared()&&unchanged==valid&&restored.originalAsset().sourceRate==44100);
        restored.setStateInformation(originalState.getData(),int(originalState.getSize()));restored.getStateInformation(unchanged);
        check("legacy AIR1 restore replaces previous mix with full wet",restored.stateWasAccepted()&&restored.wetMixPercent()==100&&unchanged==originalState);
        IrAsset decoded;check("MIR1 is processor envelope not accepted asset",!IrAssetCodec::decode({static_cast<const uint8_t*>(valid.getData()),valid.getSize()},decoded,error));
        for(int variant=0;variant<8;++variant){restored.setStateInformation(valid.getData(),int(valid.getSize()));restored.prepareToPlay(48000,256);auto malformed=valid;
            if(variant==0)malformed.setSize(7);
            if(variant==1)static_cast<uint8_t*>(malformed.getData())[3]='2';
            if(variant==2)malformed.append("x",1);
            if(variant==3)static_cast<uint8_t*>(malformed.getData())[24]^=1;
            if(variant>=4){const float invalid=variant==4?-1.f:variant==5?101.f:variant==6?std::numeric_limits<float>::quiet_NaN():std::numeric_limits<float>::infinity();
                const auto word=std::bit_cast<uint32_t>(invalid);for(unsigned byte=0;byte<4;++byte)static_cast<uint8_t*>(malformed.getData())[4+byte]=uint8_t(word>>(8*byte));}
            restored.setStateInformation(malformed.getData(),int(malformed.getSize()));restored.prepareToPlay(48000,256);restored.getStateInformation(unchanged);
            check("invalid MIR1 fails closed without asset fallback "+juce::String(variant),!restored.stateWasAccepted()&&!restored.isConfigured()&&!restored.isPrepared()&&!restored.stateSaveSucceeded()&&unchanged.getSize()==0);
        }
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));result->setProperty("maximumError",worst);result->setProperty("rmsError",worstRms);
    result->setProperty("claimLimit","Processor numeric/state/lifecycle only; cross-rate PCM validates qualified SRC wiring, no registry/UI/worker/endpoint/ARM or realtime deadline qualification.");return juce::var(result);
}

// Separate focused entrypoint: no replay of the legacy 6x8x3 rate matrix above.
juce::var runMatrixIrHeadroomTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        cases.add(juce::var(item)); failed += !passed;
    };
    juce::MidiBuffer midi; std::string error;
    constexpr std::array<std::size_t, 6> chunks{1, 17, 256, 7, 512, 31};
    auto owner = std::make_unique<MatrixIrProcessor>(); auto& processor = *owner;
    const auto& parameters = processor.getParameters();
    auto* mixParameter = parameters.size() > 0 ? dynamic_cast<juce::AudioParameterFloat*>(parameters[0]) : nullptr;
    auto* trimParameter = parameters.size() > 1 ? dynamic_cast<juce::AudioParameterFloat*>(parameters[1]) : nullptr;
    check("trim appended at index1 retains mix index0 and bounded .01dB/default0 contract",
          parameters.size() == 2 && mixParameter && trimParameter && mixParameter->getParameterID() == "mix"
          && trimParameter->getParameterID() == "trim" && trimParameter->getName(100) == "Output trim (dB)"
          && trimParameter->getNormalisableRange().start == -24 && trimParameter->getNormalisableRange().end == 12
          && trimParameter->getNormalisableRange().interval == .01f && processor.wetMixPercent() == 100
          && processor.outputTrimDb() == 0 && std::isnan(processor.preparedMaximumGainBound()));
    bool valid = processor.setParameterPlain("trim", -24) && processor.outputTrimDb() == -24
        && processor.setParameterPlain("trim", 12) && processor.outputTrimDb() == 12
        && processor.setParameterPlain("trim", -6.5f);
    for (float bad : {-24.01f, 12.01f, std::numeric_limits<float>::quiet_NaN(),
                      std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()})
        valid &= !processor.setParameterPlain("trim", bad) && processor.outputTrimDb() == -6.5f;
    check("plain trim rejects invalid values without changing mix or trim", valid
          && !processor.setParameterPlain("unknown", 0) && processor.wetMixPercent() == 100);
    processor.setParameterPlain("trim", 0);

    auto asset = makeAsset(3, 48000);
    asset.matrix[0] = {.5f, -.25f, .25f};       // L1 = 1
    asset.matrix[1] = {-.75f, .5f, .25f};      // L1 = 1.5
    asset.matrix[2] = {.25f, -.25f, 0.f};      // L1 = .5
    asset.matrix[3] = {1.f, -.5f, .25f};       // L1 = 1.75
    const bool installed = processor.setOriginalAsset(asset, error);
    check("authored asset has no prepared gain bound", installed && processor.isConfigured()
          && !processor.isPrepared() && std::isnan(processor.preparedMaximumGainBound()));
    processor.prepareToPlay(48000, 256);
    check("signed off-diagonal taps use output rows not DC sums or columns", processor.isPrepared()
          && processor.preparedMaximumGainBound() == 2.5 && processor.getLatencySamples() == 256
          && processor.requiredHistorySamples() == 258);
    const auto history = processor.preparedInputHistorySamples();
    const auto tail = processor.getTailLengthSeconds();
    processor.setParameterPlain("mix", 0); processor.setParameterPlain("trim", 12); processor.reset();
    check("prepared coefficient bound is independent of MIX trim and transient history",
          processor.preparedMaximumGainBound() == 2.5 && processor.getLatencySamples() == 256
          && processor.preparedInputHistorySamples() == history && processor.getTailLengthSeconds() == tail);
    auto invalidAsset = asset; invalidAsset.matrix[0][0] = std::numeric_limits<float>::quiet_NaN();
    check("rejected authored replacement preserves the working bound", !processor.setOriginalAsset(invalidAsset, error)
          && processor.isPrepared() && processor.preparedMaximumGainBound() == 2.5);
    processor.releaseResources();
    check("release invalidates bound while preserving original document", !processor.isPrepared()
          && std::isnan(processor.preparedMaximumGainBound()) && processor.isConfigured()
          && processor.originalAsset().metadata.provenance == asset.metadata.provenance);
    processor.prepareToPlay(48000, 256); const bool preparedAgain = processor.isPrepared();
    processor.prepareToPlay(12345, 256);
    check("failed reprepare cannot expose an old bound or kernel", preparedAgain && !processor.isPrepared()
          && std::isnan(processor.preparedMaximumGainBound()) && processor.getLatencySamples() == 0);
    processor.prepareToPlay(48000, 256); const bool replaced = processor.setOriginalAsset(asset, error);
    check("successful asset replacement invalidates derived bound", replaced && !processor.isPrepared()
          && std::isnan(processor.preparedMaximumGainBound()));
    {
        auto quiet = makeAsset(1, 48000); for (auto& path : quiet.matrix) path[0] = 0.f;
        processor.setOriginalAsset(quiet, error); processor.prepareToPlay(48000, 17);
        check("zero wet matrix still reserves unity for aligned dry MIX", processor.isPrepared()
              && processor.preparedMaximumGainBound() == 1);
    }
    {
        // Signs attain the left row L1 at input time2. This rejects a DC or
        // diagonal-only estimate and demonstrates a fixed scalar, not limiting.
        auto witnessOwner = std::make_unique<MatrixIrProcessor>(); auto& witnessProcessor = *witnessOwner;
        witnessProcessor.setOriginalAsset(asset, error); witnessProcessor.prepareToPlay(48000, 17);
        StereoPcm witness; for (auto& channel : witness) channel.resize(513);
        witness[0][0] = 1; witness[0][1] = -1; witness[0][2] = 1;
        witness[1][0] = 1; witness[1][1] = 1; witness[1][2] = -1;
        const auto untrimmed = renderHeadroomBlocks(witnessProcessor, witness, chunks, midi);
        const auto fixedTrim = float(std::floor(-20. * std::log10(2.5) * 100.) / 100.);
        witnessProcessor.setParameterPlain("trim", fixedTrim); witnessProcessor.reset();
        const auto attenuated = renderHeadroomBlocks(witnessProcessor, witness, chunks, midi);
        const auto gain = std::pow(10., double(witnessProcessor.outputTrimDb()) / 20.);
        double errorPeak = 0, samplePeak = 0; bool finitePcm = true;
        for (std::size_t c = 0; c < 2; ++c) for (std::size_t i = 0; i < witness[0].size(); ++i)
        {
            finitePcm &= std::isfinite(attenuated[c][i]);
            errorPeak = std::max(errorPeak, std::abs(double(attenuated[c][i]) - double(untrimmed[c][i]) * gain));
            samplePeak = std::max(samplePeak, std::abs(double(attenuated[c][i])));
        }
        check("L1 witness reaches2.5 and fixed trim scales it without clipping or limiting", finitePcm
              && std::abs(double(untrimmed[0][258]) - 2.5) <= 1e-6 && samplePeak <= 1.000001
              && errorPeak <= 1e-6 && witnessProcessor.preparedMaximumGainBound() == 2.5);
    }
    {
        auto convertedAsset = makeAsset(1, 44100);
        convertedAsset.matrix[0][0] = 1; convertedAsset.matrix[1][0] = .5f;
        convertedAsset.matrix[2][0] = convertedAsset.matrix[3][0] = .25f;
        auto convertedOwner = std::make_unique<MatrixIrProcessor>(); auto& converted = *convertedOwner;
        converted.setOriginalAsset(convertedAsset, error); juce::MemoryBlock before; converted.getStateInformation(before);
        converted.prepareToPlay(48000, 17); IrResampler::Result derived;
        const bool resampled = IrResampler::convert(convertedAsset.matrix, 44100, 48000, derived, error);
        std::array<long double, 4> l1{};
        if (resampled) for (std::size_t path = 0; path < 4; ++path)
            for (auto tap : derived.matrix[path]) l1[path] += std::abs(static_cast<long double>(tap));
        const auto expected = std::max({1.L, l1[0] + l1[1], l1[2] + l1[3]});
        check("bound uses actual SRC float taps including negative filter wings", resampled && converted.isPrepared()
              && std::abs(converted.preparedMaximumGainBound() - double(expected)) <= 1e-12 * double(expected)
              && std::abs(double(expected) - 1.5) > .001);
        juce::MemoryBlock after; converted.getStateInformation(after);
        check("SRC headroom calculation leaves PDC tail original coefficients and provenance unchanged", converted.isPrepared()
              && converted.getLatencySamples() == int(256 + expectedD(44100, 48000))
              && converted.requiredHistorySamples() == 256 + derived.matrix[0].size() - 1
              && converted.stateSaveSucceeded() && after == before && converted.originalAsset().sourceRate == 44100);
    }

    StereoPcm input; for (auto& channel : input) channel.resize(2049);
    for (std::size_t i = 0; i < input[0].size(); ++i)
    {
        input[0][i] = i < 700 ? float(.125 * std::sin(.17 * double(i))) : 0.f;
        input[1][i] = i < 911 ? float(.0625 * std::cos(.11 * double(i))) : -0.f;
    }
    auto directOwner = std::make_unique<MatrixConvolver>();
    const bool directPrepared = directOwner->prepare(asset.matrix);
    StereoPcm wet = input;
    directOwner->process(input[0].data(), input[1].data(), wet[0].data(), wet[1].data(), input[0].size());
    for (float mix : {0.f, 37.5f, 100.f})
    {
        auto baselineOwner = std::make_unique<MatrixIrProcessor>(); auto& baseline = *baselineOwner;
        baseline.setOriginalAsset(asset, error); baseline.setParameterPlain("mix", mix); baseline.prepareToPlay(48000, 17);
        const auto baselinePcm = renderHeadroomBlocks(baseline, input, chunks, midi);
        bool exact = directPrepared && baseline.isPrepared();
        for (std::size_t c = 0; c < 2; ++c) for (std::size_t i = 0; i < input[0].size(); ++i)
        {
            const float dry = i >= 256 ? input[c][i - 256] : 0.f;
            const float expected = mix == 100 ? wet[c][i] : mix == 0 ? dry
                : float(double(mix / 100.f) * wet[c][i] + (1. - double(mix / 100.f)) * dry);
            exact &= std::bit_cast<std::uint32_t>(baselinePcm[c][i]) == std::bit_cast<std::uint32_t>(expected);
        }
        check("zero trim preserves exact established core/dry MIX samples " + juce::String(mix), exact);
        auto trimmedOwner = std::make_unique<MatrixIrProcessor>(); auto& trimmed = *trimmedOwner;
        trimmed.setOriginalAsset(asset, error); trimmed.setParameterPlain("mix", mix); trimmed.setParameterPlain("trim", -6.5f);
        trimmed.prepareToPlay(48000, 17); const auto actual = renderHeadroomBlocks(trimmed, input, chunks, midi);
        double peak = 0;
        const auto gain = std::pow(10., -6.5 / 20.);
        for (std::size_t c = 0; c < 2; ++c) for (std::size_t i = 0; i < input[0].size(); ++i)
            peak = std::max(peak, std::abs(double(actual[c][i]) - double(baselinePcm[c][i]) * gain));
        check("settled output trim scales entire internal MIX " + juce::String(mix), trimmed.isPrepared() && peak <= 2e-7
              && trimmed.getLatencySamples() == baseline.getLatencySamples()
              && trimmed.getTailLengthSeconds() == baseline.getTailLengthSeconds()
              && trimmed.preparedMaximumGainBound() == 2.5);
    }

    {
        auto gainAsset = makeAsset(1, 48000); for (auto& path : gainAsset.matrix) path[0] = 0;
        gainAsset.matrix[0][0] = gainAsset.matrix[3][0] = .25f;
        auto rampOwner = std::make_unique<MatrixIrProcessor>(); auto& ramp = *rampOwner;
        auto wholeOwner = std::make_unique<MatrixIrProcessor>(); auto& whole = *wholeOwner;
        StereoPcm prime; for (auto& channel : prime) channel.resize(1024);
        std::fill(prime[0].begin(), prime[0].end(), .25f); std::fill(prime[1].begin(), prime[1].end(), -.5f);
        for (auto* item : {&ramp, &whole})
        {
            item->setOriginalAsset(gainAsset, error); item->setParameterPlain("mix", 37.5f); item->prepareToPlay(48000, 17);
            renderHeadroomBlocks(*item, prime, chunks, midi);
        }
        auto* rampTrim = dynamic_cast<juce::RangedAudioParameter*>(ramp.getParameters()[1]);
        // Ordinary callers own gestures; setter owns only target validation.
        if (rampTrim) rampTrim->beginChangeGesture();
        ramp.setParameterPlain("trim", -12); whole.setParameterPlain("trim", -12);
        if (rampTrim) rampTrim->endChangeGesture();
        StereoPcm steady; for (auto& channel : steady) channel.resize(1177);
        std::fill(steady[0].begin(), steady[0].end(), .25f); std::fill(steady[1].begin(), steady[1].end(), -.5f);
        constexpr std::array<std::size_t, 1> oneBlock{1177};
        StereoPcm firstPart, rest;
        for (std::size_t c = 0; c < 2; ++c)
        {
            firstPart[c].assign(steady[c].begin(), steady[c].begin() + 73);
            rest[c].assign(steady[c].begin() + 73, steady[c].end());
        }
        auto rampPcm = renderHeadroomBlocks(ramp, firstPart, chunks, midi);
        juce::MemoryBlock midRamp; ramp.getStateInformation(midRamp);
        const auto restPcm = renderHeadroomBlocks(ramp, rest, chunks, midi);
        for (std::size_t c = 0; c < 2; ++c) rampPcm[c].insert(rampPcm[c].end(), restPcm[c].begin(), restPcm[c].end());
        const auto wholePcm = renderHeadroomBlocks(whole, steady, oneBlock, midi);
        bool linear = true, stereo = true;
        const auto targetGain = std::pow(10., -12. / 20.);
        constexpr double base = .25 * (1. - .75 * .375);
        for (std::size_t i = 0; i < steady[0].size(); ++i)
        {
            const auto expectedGain = 1. + (targetGain - 1.) * std::min(1., double(i + 1) / 960.);
            linear &= std::abs(double(rampPcm[0][i]) - base * expectedGain) <= 2e-5;
            stereo &= std::abs(double(rampPcm[1][i]) + 2. * rampPcm[0][i]) <= 1e-7;
        }
        check("20ms trim ramp is linear in gain continuous across callbacks and reaches target", linear
              && rampPcm[0].front() < base && rampPcm[0].front() > base * targetGain
              && std::abs(double(rampPcm[0].back()) - base * targetGain) <= 2e-7);
        check("one shared output gain serves both channels and callback partitions", stereo && rampPcm == wholePcm);
        juce::MemoryBlock settled; ramp.getStateInformation(settled);
        check("trim state stores target not smoother position or prepared bound", ramp.stateSaveSucceeded()
              && midRamp == settled && std::memcmp(settled.getData(), "MIR2", 4) == 0
              && ramp.preparedMaximumGainBound() == 1 && ramp.getLatencySamples() == 256
              && ramp.requiredHistorySamples() == 256);
        ramp.setParameterPlain("trim", 6); // Re-target a running stream without resetting its convolution/dry history.
        const auto raised = renderHeadroomBlocks(ramp, steady, chunks, midi);
        const auto raisedTarget = std::pow(10., 6. / 20.);
        check("live trim retarget starts from previous current gain rather than unity",
              std::abs(double(raised[0].front()) - base * (targetGain + (raisedTarget - targetGain) / 960.)) <= 2e-6
              && std::abs(double(raised[0].back()) - base * raisedTarget) <= 2e-6);
        ramp.setParameterPlain("trim", -6.5f); ramp.reset();
        const auto resetPcm = renderHeadroomBlocks(ramp, prime, chunks, midi);
        bool resetSettled = true;
        for (std::size_t i = 0; i < prime[0].size(); ++i)
        {
            const auto expected = i < 256 ? 0. : base * std::pow(10., -6.5 / 20.);
            resetSettled &= std::abs(double(resetPcm[0][i]) - expected) <= 2e-7
                && std::abs(double(resetPcm[1][i]) + 2. * expected) <= 4e-7;
        }
        check("reset clears wet/dry histories and adopts current trim without startup ramp", resetSettled);
    }

    {
        auto stateOwner = std::make_unique<MatrixIrProcessor>(); auto& state = *stateOwner;
        const auto stateAsset = makeAsset(17, 44100); state.setOriginalAsset(stateAsset, error);
        std::vector<std::uint8_t> encoded; const bool encodedAsset = IrAssetCodec::encode(stateAsset, encoded, error);
        const juce::MemoryBlock air(encoded.data(), encoded.size());
        juce::MemoryBlock saved; state.getStateInformation(saved);
        check("zero trim full wet retains exact independent AIR1 bytes", encodedAsset && state.stateSaveSucceeded() && saved == air);
        juce::MemoryBlock mir1(8, true); std::memcpy(mir1.getData(), "MIR1", 4); stateFloat(mir1, 4, 37.5f); mir1.append(air.getData(), air.getSize());
        state.setParameterPlain("mix", 37.5f); state.getStateInformation(saved);
        check("zero trim partial MIX retains exact independent MIR1 bytes", state.stateSaveSucceeded() && saved == mir1);
        bool legacy = true;
        for (const auto* old : std::array<const juce::MemoryBlock*, 2>{&air, &mir1})
        {
            state.setParameterPlain("trim", 12); state.setStateInformation(old->getData(), int(old->getSize()));
            state.getStateInformation(saved);
            legacy &= state.stateWasAccepted() && state.outputTrimDb() == 0 && saved == *old
                && std::isnan(state.preparedMaximumGainBound());
        }
        check("AIR1 and MIR1 restore resets prior trim to zero without byte changes", legacy);
        state.setParameterPlain("mix", 37.5f); state.setParameterPlain("trim", -6.5f); state.getStateInformation(saved);
        juce::MemoryBlock expected(12, true); std::memcpy(expected.getData(), "MIR2", 4);
        stateFloat(expected, 4, 37.5f); stateFloat(expected, 8, -6.5f); expected.append(air.getData(), air.getSize());
        check("nonzero trim uses exact12byte MIR2 envelope and unchanged AIR1 payload", state.stateSaveSucceeded() && saved == expected);
        auto reopenedOwner = std::make_unique<MatrixIrProcessor>(); auto& reopened = *reopenedOwner;
        reopened.setStateInformation(saved.getData(), int(saved.getSize())); juce::MemoryBlock again; reopened.getStateInformation(again);
        check("MIR2 exact roundtrip retains targets asset provenance and no prepared fallback", reopened.stateWasAccepted()
              && reopened.wetMixPercent() == 37.5f && reopened.outputTrimDb() == -6.5f && again == expected
              && reopened.originalAsset().metadata.title == stateAsset.metadata.title
              && reopened.originalAsset().metadata.provenance == stateAsset.metadata.provenance
              && reopened.originalAsset().metadata.license == stateAsset.metadata.license
              && std::isnan(reopened.preparedMaximumGainBound()));
        reopened.prepareToPlay(48000, 17); reopened.getStateInformation(again);
        check("prepared SRC and bound never enter MIR2 authored state", reopened.isPrepared()
              && std::isfinite(reopened.preparedMaximumGainBound()) && reopened.stateSaveSucceeded() && again == expected);
        reopened.setParameterPlain("trim", 0); reopened.getStateInformation(again);
        const bool partialLegacy = again == mir1;
        reopened.setParameterPlain("mix", 100); reopened.getStateInformation(again);
        check("returning trim to zero selects exact MIR1 or AIR1 legacy encoding", partialLegacy && again == air);
        auto rejects = [&](const juce::MemoryBlock& bad)
        {
            reopened.setStateInformation(expected.getData(), int(expected.getSize())); reopened.prepareToPlay(48000, 17);
            const bool priorPrepared = reopened.isPrepared();
            reopened.setStateInformation(bad.getData(), int(bad.getSize()));
            juce::AudioBuffer<float> block(2, 17); for (int c = 0; c < 2; ++c) std::fill_n(block.getWritePointer(c), 17, 1.f);
            reopened.processBlock(block, midi); juce::MemoryBlock failedState; reopened.getStateInformation(failedState);
            return priorPrepared && !reopened.stateWasAccepted() && !reopened.isConfigured() && !reopened.isPrepared()
                && std::isnan(reopened.preparedMaximumGainBound()) && reopened.getLatencySamples() == 0
                && reopened.wetMixPercent() == 100 && reopened.outputTrimDb() == 0
                && reopened.originalAsset().matrix[0].empty() && block.getMagnitude(0, 17) == 0
                && !reopened.stateSaveSucceeded() && failedState.getSize() == 0;
        };
        bool rejected = true;
        for (std::size_t length = 0; length < 12; ++length)
        { auto bad = expected; bad.setSize(length); rejected &= rejects(bad); }
        for (const auto offset : {std::size_t(4), std::size_t(8)})
            for (float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                                -std::numeric_limits<float>::infinity(), offset == 4 ? -1.f : -24.01f,
                                offset == 4 ? 101.f : 12.01f})
            { auto bad = expected; stateFloat(bad, offset, value); rejected &= rejects(bad); }
        auto truncated = expected; truncated.setSize(truncated.getSize() - 1); rejected &= rejects(truncated);
        auto extra = expected; extra.append("x", 1); rejected &= rejects(extra);
        auto version = expected; static_cast<char*>(version.getData())[3] = '3'; rejected &= rejects(version);
        auto corruptAsset = expected; static_cast<std::uint8_t*>(corruptAsset.getData())[12 + 16] ^= 1; rejected &= rejects(corruptAsset);
        check("bad MIR2 headers ranges numbers payload hashes and suffixes discard prior prepared asset", rejected);
    }
    auto* result = new juce::DynamicObject(); result->setProperty("count", cases.size()); result->setProperty("failed", failed);
    result->setProperty("cases", juce::var(cases));
    result->setProperty("claimLimit", "Focused converted-float FIR sample bound, post-MIX trim PCM and state/lifecycle only; excludes true peak, host mix/downstream/clock, UI, endpoints, runtime scheduling and sound-quality guarantees.");
    return juce::var(result);
}

// Finite actual-processor PCM diagnostic, independent of the full graph suite.
juce::var runMatrixIrRampTests(const juce::File& directory)
{
    auto* report = new juce::DynamicObject; juce::var result(report); report->setProperty("failed", 1);
    if (directory.exists() || directory.createDirectory().failed()) return result;
    juce::Array<juce::var> rows; int failed = 0;
    for (const auto rate : audioSampleRates) for (int scenario = 0; scenario < 4; ++scenario)
    {
        std::vector<float> firstPartition;
        for (int partition = 0; partition < 3; ++partition)
        {
            const bool isMix = scenario < 2, up = (scenario & 1) != 0;
            IrAsset gain; gain.sourceRate = rate;
            for (auto& path : gain.matrix) path.assign(1, 0.f);
            gain.matrix[0][0] = gain.matrix[3][0] = .25f;
            MatrixIrProcessor effect; std::string error;
            bool healthy = effect.setOriginalAsset(gain, error);
            effect.setParameterPlain("mix", isMix && up ? 0.f : 100.f);
            effect.setParameterPlain("trim", !isMix && up ? -24.f : 0.f);
            const float start = isMix ? effect.wetMixPercent() / 100.f
                : juce::Decibels::decibelsToGain(effect.outputTrimDb());
            effect.prepareToPlay(rate, 17); healthy &= effect.isPrepared();
            juce::MidiBuffer midi; juce::AudioBuffer<float> prime(2, 1024);
            for (int c = 0; c < 2; ++c) std::fill_n(prime.getWritePointer(c), 1024, 1.f);
            effect.processBlock(prime, midi);
            effect.setParameterPlain(isMix ? "mix" : "trim", isMix ? (up ? 100.f : 0.f) : (up ? 0.f : -24.f));
            const float target = isMix ? effect.wetMixPercent() / 100.f
                : juce::Decibels::decibelsToGain(effect.outputTrimDb());
            const int frames = int(std::floor(rate * .02));
            juce::SmoothedValue<float> oldFloat(start); oldFloat.reset(rate, .02);
            oldFloat.setCurrentAndTargetValue(start); oldFloat.setTargetValue(target);
            std::vector<float> pcm; pcm.reserve(size_t(frames + 97) * 2);
            double worst = 0, oldAgreement = 0; int worstAt = -1; float worstActual = 0; double worstExpected = 0;
            int at = 0, chunk = 0; const int irregular[]{1,7,127,256,31};
            while (at < frames + 97)
            {
                const int hint = partition == 0 ? irregular[chunk++ % 5] : partition == 1 ? 1 : 8192;
                const int count = std::min(hint, frames + 97 - at); juce::AudioBuffer<float> audio(2, count);
                for (int c = 0; c < 2; ++c) std::fill_n(audio.getWritePointer(c), count, 1.f);
                effect.processBlock(audio, midi);
                for (int n = 0; n < count; ++n)
                {
                    const double fraction = std::min(1., double(at + n + 1) / frames);
                    const double coefficient = double(start) + (double(target) - start) * fraction;
                    const double expected = isMix ? .25 * coefficient + (1. - coefficient) : .25 * coefficient;
                    const float old = oldFloat.getNextValue();
                    const float predicted = isMix ? float(double(old) * .25 + (1. - double(old))) : .25f * old;
                    for (int c = 0; c < 2; ++c)
                    {
                        const auto actual = audio.getSample(c, n); pcm.push_back(actual);
                        const auto difference = std::abs(double(actual) - expected);
                        if (difference > worst) { worst = difference; worstAt = at + n; worstActual = actual; worstExpected = expected; }
                        oldAgreement = std::max(oldAgreement, std::abs(double(actual) - predicted));
                        healthy &= std::isfinite(actual) && actual >= .25f * std::min(start, target) - 1e-7
                            && actual <= (isMix ? 1. : .25 * std::max(start, target)) + 1e-7;
                    }
                }
                at += count;
            }
            const bool samePartition = partition == 0 || pcm == firstPartition;
            if (partition == 0) firstPartition = pcm;
            const float endpoint = isMix ? float(.25 * double(target) + (1. - double(target))) : .25f * target;
            const bool endpointExact = pcm.size() >= 2 && pcm[pcm.size()-1] == endpoint && pcm[pcm.size()-2] == endpoint;
            const auto stem = juce::String(rate) + "-" + juce::String(scenario) + "-" + juce::String(partition);
            const auto file = directory.getChildFile(stem + ".f32");
            const bool written = file.replaceWithData(pcm.data(), pcm.size() * sizeof(float));
            auto* row = new juce::DynamicObject;
            row->setProperty("rate", int(rate)); row->setProperty("scenario", scenario); row->setProperty("partition", partition);
            row->setProperty("startCoefficient", double(start)); row->setProperty("targetCoefficient", double(target));
            row->setProperty("rampFrames", frames); row->setProperty("worstPcmError", worst); row->setProperty("worstFrame", worstAt);
            row->setProperty("worstActual", double(worstActual)); row->setProperty("worstExpected", worstExpected);
            row->setProperty("oldFloatPredictionDifference", oldAgreement); row->setProperty("partitionExact", samePartition);
            row->setProperty("endpointExact", endpointExact); row->setProperty("latency", effect.getLatencySamples());
            row->setProperty("rawPcmFile", file.getFullPathName()); row->setProperty("sampleFormat", "stereo-interleaved-float32-le");
            const bool passed = healthy && written && samePartition && endpointExact && effect.getLatencySamples() == 256 && worst < 2e-7;
            row->setProperty("passed", passed); failed += !passed; rows.add(juce::var(row));
        }
    }
    report->setProperty("cases", rows); report->setProperty("count", rows.size()); report->setProperty("failed", failed);
    report->setProperty("audioStreamsStarted", false); report->setProperty("precisionLimit", 2e-7);
    report->setProperty("scope", "Actual finite MatrixIR PCM ramps at nominal rates; analytic same-rate single-tap oracle, original float-step countermodel, partition/endpoints/PDC. No hardware, system route, acoustic or timing qualification.");
    return result;
}
}
