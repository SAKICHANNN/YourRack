#include "audio/MidSideProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/ChannelAlignmentProcessor.h"
#include <limits>
#include <vector>

namespace aura {
juce::var runMidSideTests() {
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const juce::String& name, bool passed) {
        auto* value = new juce::DynamicObject(); value->setProperty("name", name); value->setProperty("passed", passed);
        cases.add(juce::var(value)); failed += !passed;
    };
    const float maximum = std::numeric_limits<float>::max();
    {
        const std::array<float, 10> left{1,1,-1,-1,.75f,-.25f,0,maximum,-maximum,.5f};
        const std::array<float, 10> right{1,-1,1,-1,-.25f,.75f,0,maximum,maximum,-.5f};
        const std::array<float, 10> mid{1,0,0,-1,.25f,.25f,0,maximum,0,0};
        const std::array<float, 10> side{0,1,-1,0,.5f,-.5f,0,0,-maximum,.5f};
        auto a = left, b = right;
        check("half-sum encoder matches independent exact hand vectors and finite extremes",
            MidSideKernel::process(MidSideMode::encode,a.data(),b.data(),a.size()) && a==mid && b==side);
        check("unity inverse recovers exact hand vectors without gain normalization",
            MidSideKernel::process(MidSideMode::decode,a.data(),b.data(),a.size()) && a==left && b==right);
        float m=.75f,s=.75f;
        check("decoder preserves representable peaks above full scale instead of clipping", MidSideKernel::process(MidSideMode::decode,&m,&s,1) && m==1.5f && s==0);
        m=maximum;s=maximum;
        check("decoder rejects unrepresentable result rather than producing infinity", !MidSideKernel::process(MidSideMode::decode,&m,&s,1) && m==0 && s==0);
        m=std::numeric_limits<float>::quiet_NaN();s=.1f;
        check("invalid input is explicitly rejected", !MidSideKernel::process(MidSideMode::encode,&m,&s,1) && m==0 && s==0);
        check("unknown operation and aliased channels reject", !MidSideKernel::process(static_cast<MidSideMode>(3),&m,&s,1)
            && !MidSideKernel::process(MidSideMode::encode,&m,&m,1));
        check("zero-length valid operation needs no audio pointers", MidSideKernel::process(MidSideMode::encode,nullptr,nullptr,0));
    }
    {
        std::vector<float> left(10000),right(10000); uint32_t seed=15298;
        for (std::size_t i=0;i<left.size();++i) {
            seed=seed*1664525u+1013904223u;left[i]=float(int(seed>>8)-8388608)*(.75f/8388608);
            seed=seed*1664525u+1013904223u;right[i]=float(int(seed>>8)-8388608)*(.75f/8388608);
        }
        const auto beforeL=left,beforeR=right;
        bool bounded=MidSideKernel::process(MidSideMode::encode,left.data(),right.data(),left.size())
            && MidSideKernel::process(MidSideMode::decode,left.data(),right.data(),left.size());
        for (std::size_t i=0;i<left.size();++i)
            bounded &= std::abs(left[i]-beforeL[i])<=std::ldexp(1.f,-23) && std::abs(right[i]-beforeR[i])<=std::ldexp(1.f,-23);
        check("bounded float roundtrip error on fixed independent stereo sequence",bounded);
    }
    PluginLibrary library;
    for (const auto mode : {MidSideMode::encode,MidSideMode::decode}) {
        const juce::String id=mode==MidSideMode::encode?"ms-encode":"ms-decode";
        auto slot=library.builtin(id);auto* matrix=slot?dynamic_cast<MidSideProcessor*>(slot->processor.get()):nullptr;
        check(id+" registry fixes mode stereo buses zero latency and no fake parameters",matrix && matrix->mode()==mode
            && matrix->getTotalNumInputChannels()==2 && matrix->getTotalNumOutputChannels()==2
            && matrix->getLatencySamples()==0 && matrix->getTailLengthSeconds()==0 && matrix->getParameters().isEmpty());
        if (!matrix) continue;
        juce::MemoryBlock state;matrix->getStateInformation(state);
        const std::array<uint8_t,8> golden{'M','S','X','1',uint8_t(mode),0,0,0};
        check(id+" exact mode-bound eight-byte state",state.getSize()==golden.size() && std::memcmp(state.getData(),golden.data(),golden.size())==0);
        for (int variant=0;variant<5;++variant) {
            auto bad=golden;int bytes=8;
            if(variant==0)bytes=7;
            if(variant==1)bytes=0;
            if(variant==2)bad[3]='2';
            if(variant==3)bad[4]=mode==MidSideMode::encode?2:1;
            if(variant==4)bad[7]=1;
            matrix->setStateInformation(bad.data(),bytes);matrix->prepareToPlay(48000,256);
            check(id+" rejects malformed/opposite state without preparation "+juce::String(variant),!matrix->stateWasAccepted()&&!matrix->isPrepared()&&matrix->mode()==mode);
        }
        std::array<uint8_t,9> extra{};std::copy(golden.begin(),golden.end(),extra.begin());
        matrix->setStateInformation(extra.data(),int(extra.size()));
        check(id+" rejects trailing state byte",!matrix->stateWasAccepted());
        matrix->setStateInformation(golden.data(),int(golden.size()));
        for(uint32_t rate:internalProcessingSampleRates) {
            matrix->prepareToPlay(rate,256);
            juce::AudioBuffer<float> pcm(2,1);juce::MidiBuffer midi;pcm.setSample(0,0,.75f);pcm.setSample(1,0,-.25f);
            matrix->processBlock(pcm,midi);
            check(id+" real processor arithmetic at "+juce::String(rate),matrix->isPrepared()&&!matrix->processingFailed()
                && pcm.getSample(0,0)==(mode==MidSideMode::encode?.25f:.5f) && pcm.getSample(1,0)==(mode==MidSideMode::encode?.5f:1.f));
            matrix->releaseResources();
        }
        matrix->prepareToPlay(12345,256);check(id+" rejects unsupported processing rate",!matrix->isPrepared());
        matrix->prepareToPlay(48000,0);check(id+" rejects invalid block geometry",!matrix->isPrepared());
        matrix->prepareToPlay(48000,256);juce::AudioBuffer<float> bad(2,1);bad.setSample(0,0,std::numeric_limits<float>::infinity());bad.setSample(1,0,0);juce::MidiBuffer midi;
        matrix->processBlock(bad,midi);matrix->reset();
        check(id+" processing fault is sticky across reset and silences block",matrix->processingFailed()&&bad.getMagnitude(0,1)==0);
        matrix->prepareToPlay(48000,256);check(id+" fresh preparation clears audio fault",matrix->isPrepared()&&!matrix->processingFailed());
    }
    auto pair = [&](ProcessGraph& graph,bool attenuateSide) {
        graph.protection=false;
        graph.lanes[0]->slots.push_back(library.builtin("ms-encode"));
        if(attenuateSide) {
            auto slot=library.builtin("channel-alignment");auto* trim=dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get());
            if(!trim||!trim->setParameterPlain("rightGainDb",-6))return false;
            graph.lanes[0]->slots.push_back(std::move(slot));
        }
        graph.lanes[0]->slots.push_back(library.builtin("ms-decode"));return true;
    };
    for(uint32_t rate:internalProcessingSampleRates)for(bool alias:{false,true}) {
        auto graph=std::make_unique<ProcessGraph>();bool valid=pair(*graph,false)&&graph->prepare(rate,256).isEmpty();
        valid &= graph->pdcLatency==0 && graph->preparedInputHistory().kind==PreparedInputHistory::Kind::finite && graph->preparedInputHistory().samples==0;
        juce::AudioBuffer<float> input(2,1024),output(2,1024);
        for(int n:{1,17,256,1000}) {
            for(int i=0;i<n;++i){input.setSample(0,i,.75f);input.setSample(1,i,-.25f);}
            auto& destination=alias?input:output;
            graph->process(input.getArrayOfReadPointers(),2,destination.getArrayOfWritePointers(),2,n);
            for(int i=0;i<n;++i)valid &= destination.getSample(0,i)==.75f&&destination.getSample(1,i)==-.25f;
        }
        check("actual pair zero PDC/history irregular graph "+juce::String(rate)+(alias?" in-place":" separate"),valid&&!graph->hasPluginFailure());
        graph->stop();
    }
    for(int factor:{1,2,4,8}) {
        auto baseline=std::make_unique<ProcessGraph>(), encoded=std::make_unique<ProcessGraph>();
        baseline->protection=false;bool valid=pair(*encoded,false)
            && baseline->setOversamplingFactor(factor).isEmpty()&&encoded->setOversamplingFactor(factor).isEmpty()
            && baseline->prepare(48000,256).isEmpty()&&encoded->prepare(48000,256).isEmpty()
            && baseline->pdcLatency==encoded->pdcLatency;
        juce::AudioBuffer<float> input(2,256),plain(2,256),output(2,256);
        for(int block=0;block<12;++block) {
            for(int i=0;i<256;++i){const auto frame=block*256+i;input.setSample(0,i,float(.1*std::sin(.037*frame)));input.setSample(1,i,float(.075*std::cos(.017*frame)));}
            baseline->process(input.getArrayOfReadPointers(),2,plain.getArrayOfWritePointers(),2,256);
            encoded->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
            for(int ch=0;ch<2;++ch)for(int i=0;i<256;++i)
                valid &= std::isfinite(output.getSample(ch,i))&&std::abs(output.getSample(ch,i)-plain.getSample(ch,i))<1e-6f;
        }
        check("pair retains existing whole-chain OS clock and PDC at factor "+juce::String(factor),valid&&!encoded->hasPluginFailure());
        baseline->stop();encoded->stop();
    }
    {
        auto graph=std::make_unique<ProcessGraph>();bool valid=pair(*graph,false);
        graph->lanes[0]->slots[0]->bypass=true;valid &=graph->prepare(48000,256).isEmpty();
        juce::AudioBuffer<float> input(2,256),output(2,256);for(int i=0;i<256;++i){input.setSample(0,i,.75f);input.setSample(1,i,-.25f);}
        graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
        check("bypassing encoder alone intentionally changes domain",valid&&output.getSample(0,255)==.5f&&output.getSample(1,255)==1);
        graph->referenceInput=true;
        for(int i=0;i<8;++i)graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
        check("whole-chain reference still returns original LR",output.getSample(0,255)==.75f&&output.getSample(1,255)==-.25f&&!graph->hasPluginFailure());
        graph->stop();
    }
    {
        auto graph=std::make_unique<ProcessGraph>();bool valid=pair(*graph,true);juce::String error;
        const auto saved=graph->session(&error);valid &=error.isEmpty()&&graph->prepare(48000,256).isEmpty();
        juce::AudioBuffer<float> input(2,256),output(2,256);for(int i=0;i<256;++i){input.setSample(0,i,.75f);input.setSample(1,i,-.25f);}
        graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
        const double side=.5*std::pow(10.,-6./20.);
        check("existing channel trim processes only Side between real matrices",valid
            && std::abs(output.getSample(0,255)-(.25+side))<2e-7 && std::abs(output.getSample(1,255)-(.25-side))<2e-7);
        graph->stop();
        auto restored=std::make_unique<ProcessGraph>();
        check("saved matrix/trim/pair identities load and prepare",restored->loadSession(saved,library).isEmpty()&&!restored->hasMissing()&&restored->prepare(48000,256).isEmpty());
        restored->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
        check("reloaded selective M/S processing retains response",std::abs(output.getSample(0,255)-(.25+side))<2e-7&&std::abs(output.getSample(1,255)-(.25-side))<2e-7);
        restored->stop();
        const auto bytes=saved["lanes"][0]["slots"][0]["state"].toString();
        check("machine duplication keeps fixed operation and state",restored->duplicateSlot(0,0,0,library).isEmpty()
            && restored->lanes[0]->slots.size()==4 && restored->session()["lanes"][0]["slots"][3]["state"].toString()==bytes
            && restored->session()["lanes"][0]["slots"][3]["builtin"].toString()=="ms-encode");
        auto damaged=saved.clone();auto decoder=library.builtin("ms-decode");juce::MemoryBlock wrong;decoder->processor->getStateInformation(wrong);
        damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state",wrong.toBase64Encoding());
        auto missing=std::make_unique<ProcessGraph>();
        check("opposite operation state stays missing with original bytes",missing->loadSession(damaged,library).isEmpty()&&missing->hasMissing()
            && missing->prepare(48000,256).isNotEmpty()&&missing->session()["lanes"][0]["slots"][0]["state"].toString()==wrong.toBase64Encoding());
        for (int index : {0,2}) {
            const auto stateText=juce::MemoryBlock().toBase64Encoding();
            juce::MemoryBlock decoded;const bool decodes=decoded.fromBase64Encoding(stateText);
            auto emptyState=saved.clone();
            emptyState["lanes"][0]["slots"][index].getDynamicObject()->setProperty("state",stateText);
            auto rejected=std::make_unique<ProcessGraph>();
            check("empty decoded state stays missing and retains text "+juce::String(index),
                decodes && decoded.getSize()==0 && rejected->loadSession(emptyState,library).isEmpty() && rejected->hasMissing()
                && rejected->prepare(48000,256).isNotEmpty()
                && rejected->session()["lanes"][0]["slots"][index]["state"].toString()==stateText);
            emptyState["lanes"][0]["slots"][index].getDynamicObject()->setProperty("state","!");
            auto malformed=std::make_unique<ProcessGraph>();
            check("malformed outer state rejected before provider load "+juce::String(index),
                malformed->loadSession(emptyState,library).isNotEmpty() && malformed->lanes[0]->slots.empty());
        }
    }
    {
        auto graph=std::make_unique<ProcessGraph>();graph->protection=false;graph->lanes[0]->slots.push_back(library.builtin("ms-decode"));
        bool valid=graph->prepare(48000,256).isEmpty();juce::AudioBuffer<float> input(2,1),output(2,1);input.setSample(0,0,maximum);input.setSample(1,0,maximum);
        graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,1);
        check("matrix fault reaches real graph publication predicate",valid&&graph->hasPluginFailure()&&graph->pluginFailure()=="Mid/Side matrix audio processing failed."&&output.getMagnitude(0,1)==0);
        graph->stop();
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));
    return juce::var(result);
}
}
