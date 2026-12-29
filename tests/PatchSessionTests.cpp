#include "audio/PluginLibrary.h"
#include "audio/SpectralProcessor.h"
#include "audio/MatrixIrProcessor.h"
#include <algorithm>
#include <cmath>
#include <functional>

namespace aura
{
namespace
{
using Route=ProcessGraph::RouteConnection;
void pair(std::vector<Route>& routes,const juce::String& source,const juce::String& destination,int port=0)
{for(int channel=0;channel<2;++channel) routes.push_back({source,channel,destination,channel,port});}
void amount(Slot& slot,float value)
{if(auto* processor=dynamic_cast<Builtin*>(slot.processor.get())) *processor->amount=value;}
bool constantPcm(ProcessGraph& graph,float left,float right,float expectedLeft,float expectedRight)
{
    juce::AudioBuffer<float> input(2,17),output(2,17);
    for(int i=0;i<17;++i){input.setSample(0,i,left);input.setSample(1,i,right);}
    graph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,17);
    for(int i=0;i<17;++i)
        if(std::abs(output.getSample(0,i)-expectedLeft)>2e-6f||std::abs(output.getSample(1,i)-expectedRight)>2e-6f) return false;
    return true;
}
float warmth(float input,float drive){return std::tanh(input*drive)/std::tanh(drive);}
class RoutedDelay final:public EffectBase
{
public:
    explicit RoutedDelay(int latency):length(latency){setLatencySamples(latency);}
    const juce::String getName()const override{return "Offline routed delay";}
    void prepareToPlay(double,int)override{delay.prepare(length);calls=0;++prepares;}
    void processBlock(juce::AudioBuffer<float>& buffer,juce::MidiBuffer&)override{++calls;delay.process(buffer,buffer.getNumSamples());}
    void getStateInformation(juce::MemoryBlock&)override{}
    void setStateInformation(const void*,int)override{}
    int calls=0,prepares=0;
private:
    int length;Delay delay;
};
class RoutedGenerator final:public EffectBase
{
public:
    const juce::String getName()const override{return "Offline autonomous routed generator";}
    void prepareToPlay(double,int)override{calls=0;silentInputs=true;}
    void processBlock(juce::AudioBuffer<float>& buffer,juce::MidiBuffer&)override
    {
        ++calls;
        for(int channel=0;channel<2;++channel)
            for(int sample=0;sample<buffer.getNumSamples();++sample)
            {
                silentInputs &= buffer.getSample(channel,sample)==0;
                buffer.setSample(channel,sample,channel==0?.125f:-.25f);
            }
    }
    void getStateInformation(juce::MemoryBlock&)override{}
    void setStateInformation(const void*,int)override{}
    int calls=0;bool silentInputs=true;
};
class FullchainProbe final : public EffectBase
{
public:
    FullchainProbe(int samples, bool nonlinear = false) : latency(samples), cubic(nonlinear) { setLatencySamples(samples); }
    const juce::String getName() const override { return "Offline full-chain probe"; }
    void prepareToPlay(double sr, int maximumFrames) override
    { preparedRate=sr; capacity=maximumFrames; calls=maximumBlock=0; processed=0; delay.prepare(latency); }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        ++calls; maximumBlock=std::max(maximumBlock,buffer.getNumSamples()); processed+=uint64_t(buffer.getNumSamples());
        if(cubic) for(int channel=0;channel<2;++channel) for(int sample=0;sample<buffer.getNumSamples();++sample)
        { const auto value=buffer.getSample(channel,sample); buffer.setSample(channel,sample,value*value*value); }
        delay.process(buffer,buffer.getNumSamples());
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*,int) override {}
    double preparedRate=0; int capacity=0,calls=0,maximumBlock=0; uint64_t processed=0;
private:
    int latency; bool cubic; Delay delay;
};
using StereoPcm=std::array<std::vector<float>,2>;
StereoPcm fullchainRender(ProcessGraph& graph,const StereoPcm& input,const std::vector<int>& sizes)
{
    StereoPcm output{std::vector<float>(input[0].size()),std::vector<float>(input[0].size())};
    size_t position=0,block=0;
    while(position<input[0].size())
    {
        const int count=int(std::min(size_t(sizes[block++%sizes.size()]),input[0].size()-position));
        const float* in[]{input[0].data()+position,input[1].data()+position};
        float* out[]{output[0].data()+position,output[1].data()+position};
        graph.process(in,2,out,2,count);position+=size_t(count);
    }
    return output;
}
bool samePcm(const StereoPcm& a,const StereoPcm& b,int shift=0,float tolerance=0)
{
    for(int channel=0;channel<2;++channel) for(size_t sample=0;sample<a[channel].size();++sample)
    {
        const float expected=int64_t(sample)>=shift ? b[channel][sample-size_t(shift)] : 0;
        if(!std::isfinite(a[channel][sample])||std::abs(a[channel][sample]-expected)>tolerance) return false;
    }
    return true;
}
FullchainProbe* fullchainSlot(ProcessGraph& graph,PluginLibrary& library,int lane,int delay,bool cubic=false)
{
    auto slot=library.builtin("Trim");auto probe=std::make_unique<FullchainProbe>(delay,cubic);auto* pointer=probe.get();
    slot->processor=std::move(probe);(lane<0?graph.master:*graph.lanes[size_t(lane)]).slots.push_back(std::move(slot));return pointer;
}
void fullchainChecks(PluginLibrary& library,const std::function<void(const juce::String&,bool)>& check)
{
    const std::vector<int> irregular{8192,513,1,4097,777};
    StereoPcm impulse{std::vector<float>(16387),std::vector<float>(16387)};impulse[0][0]=.25f;impulse[1][0]=-.5f;
    for(int factor:{2,4,8})
    {
        const auto label=" "+juce::String(factor)+"x";
        auto graph=std::make_unique<ProcessGraph>(),direct=std::make_unique<ProcessGraph>();graph->protection=direct->protection=false;
        auto* delayed=fullchainSlot(*graph,library,0,13);
        bool ready=graph->setOversamplingFactor(factor).isEmpty()&&direct->setOversamplingFactor(factor).isEmpty()
            &&graph->prepare(48000,8192).isEmpty()&&direct->prepare(48000,8192).isEmpty();
        const auto q=int(std::round(graph->oversamplingFilterLatencySamples()*factor)),g=graph->internalGraphLatencySamples();
        const auto pad=(factor-(q+g)%factor)%factor;
        check("full-chain plugin clock block capacity and exact padded public latency"+label,ready&&g==13
            &&graph->rate==48000&&graph->blockSize==8192&&graph->internalSampleRate()==48000*factor
            &&delayed->preparedRate==48000*factor&&delayed->capacity==ProcessGraph::maxFrames
            &&graph->internalPaddingSamples()==pad&&pad>0&&graph->pdcLatency==(q+g+pad)/factor);
        check("full-chain opaque history stays unknown with conservative base coverage"+label,ready
            &&graph->preparedInputHistory().kind==PreparedInputHistory::Kind::unknown&&graph->preparedInputHistory().samples==0
            &&graph->preparedInputHistory().sampleRate==48000
            &&graph->preparedInputHistory().warmupCoverageSamples==uint64_t((2*q+g+pad+factor-1)/factor));
        const auto actual=fullchainRender(*graph,impulse,irregular),baseline=fullchainRender(*direct,impulse,irregular);
        check("odd internal graph delay is physically padded before downsampling"+label,ready
            &&samePcm(actual,baseline,graph->pdcLatency-direct->pdcLatency,2e-6f));
        check("supported 8192 base callbacks are chunked without dropping internal frames"+label,ready
            &&delayed->processed==impulse[0].size()*size_t(factor)&&delayed->maximumBlock<=ProcessGraph::maxFrames
            &&delayed->maximumBlock==ProcessGraph::maxFrames&&graph->oversizedBlocks==0);
        check("prepared or running oversampling change is refused without changing the clock"+label,
            graph->setOversamplingFactor(1).isNotEmpty()&&graph->getOversamplingFactor()==factor);
        graph->stop();direct->stop();
        // True graph bypass must retain the high-rate plugin delay and advance
        // the plugin. Its impulse matches the same physically delayed wet path.
        graph->lanes[0]->slots[0]->bypass=true;ready=graph->prepare(48000,256).isEmpty();
        const auto bypass=fullchainRender(*graph,impulse,irregular);
        check("full-chain bypass keeps plugin high-rate delay and advancing state"+label,ready&&samePcm(bypass,actual,0,2e-6f)
            &&delayed->processed==impulse[0].size()*size_t(factor));graph->stop();
        graph->referenceInput=true;ready=graph->prepare(48000,256).isEmpty(); // prepare resets temporary audition.
        graph->referenceInput=true;
        StereoPcm referenceImpulse{std::vector<float>(4096),std::vector<float>(4096)};
        referenceImpulse[0][2048]=.25f;referenceImpulse[1][2048]=-.5f;
        const auto reference=fullchainRender(*graph,referenceImpulse,{4096});
        bool aligned=ready;for(int channel=0;channel<2;++channel) for(size_t i=1100;i<reference[channel].size();++i)
            aligned&=reference[channel][i]==(int(i)==2048+graph->pdcLatency?(channel==0?.25f:-.5f):0);
        check("original reference remains unfiltered and delayed in base frames"+label,aligned);graph->stop();

        auto fanout=std::make_unique<ProcessGraph>(),serial=std::make_unique<ProcessGraph>();fanout->protection=serial->protection=false;
        auto* shared=fullchainSlot(*fanout,library,0,0,true);fullchainSlot(*fanout,library,0,5);
        fullchainSlot(*fanout,library,0,11);fullchainSlot(*fanout,library,-1,2);
        auto* single=fullchainSlot(*serial,library,0,0,true);fullchainSlot(*serial,library,0,13);
        const auto& slots=fanout->lanes[0]->slots;const auto& other=serial->lanes[0]->slots;
        std::vector<Route> routes;pair(routes,ProcessGraph::inputMachineId,slots[0]->instanceId);
        pair(routes,slots[0]->instanceId,slots[1]->instanceId);pair(routes,slots[0]->instanceId,slots[2]->instanceId);
        pair(routes,slots[1]->instanceId,ProcessGraph::sumMachineId,0);pair(routes,slots[2]->instanceId,ProcessGraph::sumMachineId,1);
        pair(routes,ProcessGraph::sumMachineId,fanout->master.slots[0]->instanceId);pair(routes,fanout->master.slots[0]->instanceId,ProcessGraph::outputMachineId);
        std::vector<Route> known;pair(known,ProcessGraph::inputMachineId,other[0]->instanceId);pair(known,other[0]->instanceId,other[1]->instanceId);
        pair(known,other[1]->instanceId,ProcessGraph::sumMachineId,0);pair(known,other[1]->instanceId,ProcessGraph::sumMachineId,1);
        pair(known,ProcessGraph::sumMachineId,ProcessGraph::outputMachineId);
        ready=fanout->setOversamplingFactor(factor).isEmpty()&&serial->setOversamplingFactor(factor).isEmpty()
            &&fanout->setRoutingConnections(routes).isEmpty()&&serial->setRoutingConnections(known).isEmpty()
            &&fanout->prepare(48000,256).isEmpty()&&serial->prepare(48000,256).isEmpty();
        const auto routed=fullchainRender(*fanout,impulse,irregular),expected=fullchainRender(*serial,impulse,{1,17,256,31});
        check("entire explicit nonlinear shared-node parallel MASTER chain runs once and aligns odd PDC"+label,ready
            &&fanout->internalGraphLatencySamples()==13&&fanout->pdcLatency==serial->pdcLatency&&samePcm(routed,expected,0,2e-6f)
            &&shared->processed==impulse[0].size()*size_t(factor)&&single->processed==shared->processed);
        fanout->stop();serial->stop();

        auto persistent=std::make_unique<ProcessGraph>(),restored=std::make_unique<ProcessGraph>();persistent->protection=false;
        persistent->lanes[0]->slots.push_back(library.builtin("Warmth"));amount(*persistent->lanes[0]->slots[0],2);
        persistent->setOversamplingFactor(factor);auto saved=persistent->session();
        saved["processing"].getDynamicObject()->setProperty("futureProcessing","retained");
        ready=restored->loadSession(saved,library).isEmpty()&&persistent->prepare(44100,513).isEmpty()&&restored->prepare(44100,513).isEmpty();
        const auto beforeSave=fullchainRender(*persistent,impulse,irregular),afterSave=fullchainRender(*restored,impulse,irregular);
        check("full-chain save reload declares semantics preserves extension and real PCM"+label,ready
            &&int(saved["processing"]["oversampling"])==factor&&saved["requiredFeatures"].getArray()->size()==1
            &&saved["requiredFeatures"][0].toString()=="fullchain-oversampling-v1"&&restored->getOversamplingFactor()==factor
            &&restored->internalSampleRate()==44100*factor&&samePcm(beforeSave,afterSave)
            &&restored->session()["processing"]["futureProcessing"].toString()=="retained");
        persistent->stop();restored->stop();const auto unchanged=juce::JSON::toString(restored->session());
        bool rejected=true;
        for(const auto invalid:juce::Array<juce::var>{juce::var(true),juce::var(4.0),juce::var("4"),juce::var(3),juce::var(16),juce::var()})
        {auto damaged=saved.clone();damaged["processing"].getDynamicObject()->setProperty("oversampling",invalid);
         rejected&=restored->loadSession(damaged,library).isNotEmpty()&&juce::JSON::toString(restored->session())==unchanged;}
        auto missing=saved.clone();missing.getDynamicObject()->removeProperty("requiredFeatures");
        auto unknown=saved.clone();unknown.getDynamicObject()->setProperty("requiredFeatures",juce::var(juce::Array<juce::var>{juce::var("unknown-dsp")}));
        auto incomplete=saved.clone();incomplete["processing"].getDynamicObject()->removeProperty("oversampling");
        auto malformed=saved.clone();malformed.getDynamicObject()->setProperty("processing",false);
        check("invalid or undeclared full-chain semantics reject transactionally"+label,rejected
            &&restored->loadSession(missing,library).isNotEmpty()&&restored->loadSession(unknown,library).isNotEmpty()
            &&restored->loadSession(incomplete,library).isNotEmpty()&&restored->loadSession(malformed,library).isNotEmpty()
            &&juce::JSON::toString(restored->session())==unchanged);

        auto finite=std::make_unique<ProcessGraph>();finite->lanes[0]->slots.push_back(library.builtin("channel-alignment"));
        ready=finite->setOversamplingFactor(factor).isEmpty()&&finite->prepare(48000,256).isEmpty();
        const auto filter=int(std::round(finite->oversamplingFilterLatencySamples()*factor));
        const auto internalHistory=uint64_t(48000*factor*.02);
        check("finite plugin ring and both FIR wings convert conservatively to base history"+label,ready
            &&finite->preparedInputHistory().kind==PreparedInputHistory::Kind::finite
            &&finite->preparedInputHistory().samples==(2*uint64_t(filter)+internalHistory+uint64_t(finite->internalPaddingSamples()+factor-1))/uint64_t(factor));finite->stop();
    }
    auto legacy=std::make_unique<ProcessGraph>(),explicitOne=std::make_unique<ProcessGraph>();legacy->protection=false;
    legacy->lanes[0]->slots.push_back(library.builtin("Warmth"));amount(*legacy->lanes[0]->slots[0],3);
    auto old=legacy->session();old.getDynamicObject()->removeProperty("processing");old.getDynamicObject()->removeProperty("requiredFeatures");
    auto one=old.clone();auto* settings=new juce::DynamicObject();settings->setProperty("oversampling",1);one.getDynamicObject()->setProperty("processing",juce::var(settings));
    bool ready=legacy->loadSession(old,library).isEmpty()&&explicitOne->loadSession(one,library).isEmpty()
        &&legacy->prepare(48000,256).isEmpty()&&explicitOne->prepare(48000,256).isEmpty();
    check("legacy missing and explicit 1x preserve exact PCM and zero filter latency",ready&&legacy->getOversamplingFactor()==1
        &&legacy->pdcLatency==0&&explicitOne->pdcLatency==0&&legacy->oversamplingFilterLatencySamples()==0
        &&samePcm(fullchainRender(*legacy,impulse,irregular),fullchainRender(*explicitOne,impulse,irregular)));legacy->stop();explicitOne->stop();
    check("unsupported factor leaves prior stopped setting unchanged",legacy->setOversamplingFactor(3).isNotEmpty()&&legacy->getOversamplingFactor()==1);
    auto limited=std::make_unique<ProcessGraph>();limited->lanes[0]->slots.push_back(library.builtin("channel-alignment"));limited->setOversamplingFactor(4);
    check("builtin prepares 352800 internal rate without reducing factor",limited->prepare(88200,256).isEmpty()
        &&limited->getOversamplingFactor()==4&&limited->internalSampleRate()==352800);
    limited->stop();
    for (int factor : {4,8})
    for (double baseRate : {44100.,48000.})
    {
        const double outputRate=baseRate*(factor==4?2:1);
        auto chain=std::make_unique<ProcessGraph>();chain->protection=false;
        for(const char* id:{"channel-alignment","stereo-field","low-q-shelf","high-q-shelf","peak-limiter","matrix-ir"})
        {
            auto slot=library.builtin(id);
            if(auto* ir=dynamic_cast<MatrixIrProcessor*>(slot->processor.get()))
            { IrAsset asset;asset.sourceRate=48000;asset.metadata={"high internal rate","synthetic","test"};
              for(auto& path:asset.matrix)path.resize(1);asset.matrix[0][0]=asset.matrix[3][0]=1;
              std::string error;check("high-rate chain original IR configures",ir->setOriginalAsset(asset,error)); }
            chain->lanes[0]->slots.push_back(std::move(slot));
        }
        const auto label=" "+juce::String(outputRate)+" Hz x"+juce::String(factor);
        const bool prepared=chain->setOversamplingFactor(factor).isEmpty()&&chain->prepare(outputRate,8192).isEmpty();
        check("six nominal builtin machines prepare together at actual internal clock"+label,prepared
            &&chain->internalSampleRate()==outputRate*factor&&chain->pdcLatency>0);
        const auto first=fullchainRender(*chain,impulse,irregular);chain->stop();
        const bool reprepared=chain->prepare(outputRate,8192).isEmpty();
        const auto second=fullchainRender(*chain,impulse,{1,17,256,31});
        double energy=0;bool finite=true;for(const auto& channel:first)for(float sample:channel)
        {finite&=std::isfinite(sample);energy+=double(sample)*sample;}
        const int q=int(std::round(chain->oversamplingFilterLatencySamples()*factor)),g=chain->internalGraphLatencySamples();
        check("high-rate builtin chain produces finite nonzero partition-invariant PCM with exact public PDC"+label,
            prepared&&reprepared&&finite&&energy>1e-4&&samePcm(first,second,0,2e-6f)
            &&chain->pdcLatency==(q+g+chain->internalPaddingSamples())/factor&&chain->oversizedBlocks==0);
        chain->stop();
    }
    check("full-chain internal product rate limit fails without silent downgrade",limited->prepare(192000,256).isNotEmpty()&&limited->getOversamplingFactor()==4
        &&limited->preparedInputHistory().kind==PreparedInputHistory::Kind::unprepared);
    {
        auto eight=std::make_unique<ProcessGraph>();
        ready=eight->setOversamplingFactor(8).isEmpty()&&eight->prepare(48000,8192).isEmpty();eight->stop();
        bool refused=ready;
        for(double excessiveRate:{48001.,88200.,96000.})
            refused&=eight->prepare(excessiveRate,256).isNotEmpty()&&eight->getOversamplingFactor()==8
                &&eight->preparedInputHistory().kind==PreparedInputHistory::Kind::unprepared;
        check("8x 48k admits exact 384k ceiling and higher output clocks refuse without fallback",refused);
    }
    {
        IrAsset asset;asset.sourceRate=48000;asset.metadata={"oversampling limit","synthetic","test"};for(auto& path:asset.matrix)path.resize(65537);asset.matrix[0][0]=asset.matrix[3][0]=.5f;
        auto ir=std::make_unique<ProcessGraph>();auto slot=library.builtin("matrix-ir");std::string error;
        const bool configured=dynamic_cast<MatrixIrProcessor*>(slot->processor.get())->setOriginalAsset(asset,error);ir->lanes[0]->slots.push_back(std::move(slot));ir->setOversamplingFactor(4);
        check("IR high-rate coefficient limit is refused rather than truncating original asset",configured&&ir->prepare(48000,256).isNotEmpty()
            &&ir->getOversamplingFactor()==4&&ir->session()["lanes"][0]["slots"][0]["state"].toString().isNotEmpty());
    }
    for(int factor:{4,8})
    {
        auto rms=std::make_unique<ProcessGraph>();rms->protection=false;rms->lanes[0]->slots.push_back(library.builtin("Trim"));rms->setOversamplingFactor(factor);
        ready=rms->prepare(48000,256).isEmpty();rms->running=true;ready&=rms->requestRmsMatch();
        StereoPcm tone{std::vector<float>(78000),std::vector<float>(78000)};for(size_t sample=0;sample<tone[0].size();++sample)
            tone[0][sample]=tone[1][sample]=float(.1*std::sin(juce::MathConstants<double>::twoPi*1000*double(sample)/48000));
        fullchainRender(*rms,tone,irregular);ProcessGraph::RmsMatch result;
        check("full-chain RMS capture and settling remain in base-rate frames "+juce::String(factor)+"x",ready&&rms->readRmsMatch(result)
            &&result.issue==ProcessGraph::RmsMatchIssue::none&&result.measuredFrames==48000
            &&result.settleFrames==24000+rms->preparedInputHistory().warmupCoverageSamples);rms->stop();
    }
    {
        constexpr size_t analysisFrames=4800,settle=2048;
        StereoPcm tone{std::vector<float>(settle+analysisFrames),std::vector<float>(settle+analysisFrames)};
        for(size_t sample=0;sample<tone[0].size();++sample)tone[0][sample]=tone[1][sample]=float(.4*std::sin(juce::MathConstants<double>::twoPi*9000*double(sample)/48000));
        const auto amplitude=[&](const StereoPcm& pcm,int hz)
        {double cosine=0,sine=0;for(size_t i=0;i<analysisFrames;++i){const auto phase=juce::MathConstants<double>::twoPi*hz*double(i)/48000;cosine+=pcm[0][settle+i]*std::cos(phase);sine+=pcm[0][settle+i]*std::sin(phase);}return 2*std::hypot(cosine,sine)/analysisFrames;};
        auto graph=std::make_unique<ProcessGraph>();graph->protection=false;fullchainSlot(*graph,library,0,0,true);graph->prepare(48000,256);
        const auto raw=fullchainRender(*graph,tone,irregular);graph->stop();
        for(int factor:{4,8})
        {
            ready=graph->setOversamplingFactor(factor).isEmpty()&&graph->prepare(48000,256).isEmpty();
            const auto filtered=fullchainRender(*graph,tone,irregular);
            check("cubic 9kHz fixture suppresses folded 21kHz third harmonic while retaining fundamental "+juce::String(factor)+"x",ready
                &&amplitude(raw,21000)>.01&&amplitude(filtered,21000)<amplitude(raw,21000)*.02
                &&std::abs(amplitude(filtered,9000)-amplitude(raw,9000))<.002);graph->stop();
        }
    }
}
}
juce::var runPatchSessionTests()
{
    juce::Array<juce::var> cases;int failed=0;
    const auto check=[&](const juce::String& name,bool passed)
    {auto* value=new juce::DynamicObject();value->setProperty("name",name);value->setProperty("passed",passed);cases.add(juce::var(value));failed+=!passed;};
    { PluginLibrary oversamplingLibrary; fullchainChecks(oversamplingLibrary,check); }
    {
        PluginLibrary sidechainLibrary; ProcessGraph source;
        auto missing = std::make_unique<Slot>();
        missing->description.name = "Retained VST3 sidechain";
        missing->description.pluginFormatName = "VST3";
        missing->description.fileOrIdentifier = "unavailable-sidechain.vst3";
        missing->identity = session::identity("VST3","vst3-cid","00112233445566778899AABBCCDDEEFF");
        missing->locator = session::locator("unavailable-platform",missing->description.fileOrIdentifier,"");
        missing->externalSidechain = true; missing->missingState.replaceAll("SCSTATE",7);
        const auto id = missing->instanceId; source.lanes[0]->slots.push_back(std::move(missing));
        std::vector<Route> edges; pair(edges,ProcessGraph::inputMachineId,id);
        pair(edges,ProcessGraph::inputMachineId,id,1); pair(edges,id,ProcessGraph::outputMachineId);
        juce::String error;
        const bool routed = source.setRoutingConnections(edges).isEmpty();
        const auto saved = source.session(&error);
        check("enabled missing VST3 sidechain declares its required semantics and two input ports", routed && error.isEmpty()
            && saved.isObject() && bool(saved["lanes"][0]["slots"][0]["externalSidechain"])
            && saved["requiredFeatures"].isArray() && saved["requiredFeatures"].getArray()->contains(juce::var("external-sidechain-v1"))
            && source.routingEndpoints()[1].inputPorts == 2);
        ProcessGraph restored;
        const bool loaded = saved.isObject() && restored.loadSession(saved,sidechainLibrary).isEmpty();
        const auto again = restored.session(&error);
        check("sidechain metadata opaque state and cables survive unavailable-provider reload", loaded && error.isEmpty()
            && restored.hasMissing() && restored.lanes[0]->slots[0]->externalSidechain
            && restored.lanes[0]->slots[0]->missingState == source.lanes[0]->slots[0]->missingState
            && restored.routingConnections() == edges && bool(again["lanes"][0]["slots"][0]["externalSidechain"]));
        check("unavailable enabled sidechain fails preparation instead of silently using main only", loaded
            && restored.prepare(48000,64).isNotEmpty()); restored.release();
        const auto baseline = juce::JSON::toString(source.session()); auto* original = source.lanes[0]->slots[0].get();
        check("wired missing sidechain cannot disable or silently delete detector cables", source.canExternalSidechain(0,0)
            && source.setExternalSidechain(0,0,false).isNotEmpty() && source.lanes[0]->slots[0].get() == original
            && source.routingConnections() == edges && juce::JSON::toString(source.session()) == baseline);
        auto replacement = sidechainLibrary.builtin("Trim");
        source.previewSlotEdit(0,0,*replacement,&error);
        check("replacement without detector cannot strand existing sidechain cables", error.isNotEmpty()
            && source.lanes[0]->slots[0].get() == original && source.routingConnections() == edges);
        auto noDetector = edges;
        noDetector.erase(std::remove_if(noDetector.begin(),noDetector.end(),[](const auto& route){return route.inputPort==1;}),noDetector.end());
        const bool disabled = source.setRoutingConnections(noDetector).isEmpty() && source.setExternalSidechain(0,0,false).isEmpty();
        const auto disabledSaved = source.session(&error);
        check("explicitly disabling an unwired missing sidechain retains state and removes the feature", disabled && error.isEmpty()
            && !source.lanes[0]->slots[0]->externalSidechain && source.lanes[0]->slots[0].get() == original
            && source.routingEndpoints()[1].inputPorts == 1 && source.routingConnections() == noDetector
            && (!disabledSaved["requiredFeatures"].isArray()
                || !disabledSaved["requiredFeatures"].getArray()->contains(juce::var("external-sidechain-v1"))));
        const auto disabledBytes = juce::JSON::toString(disabledSaved);
        check("missing provider cannot be automatically opted back into sidechain", !source.canExternalSidechain(0,0)
            && source.setExternalSidechain(0,0,true).isNotEmpty() && juce::JSON::toString(source.session()) == disabledBytes);
        if (saved.isObject())
        {
            for (int variant = 0; variant < 5; ++variant)
            {
                auto invalid = saved.clone();
                auto* object = invalid["lanes"][0]["slots"][0].getDynamicObject();
                if (variant == 0) invalid.getDynamicObject()->removeProperty("requiredFeatures");
                if (variant == 1) object->setProperty("externalSidechain", "true");
                if (variant == 2) object->setProperty("externalSidechain", false);
                if (variant == 3) invalid["requiredFeatures"].getArray()->add("external-sidechain-v1");
                if (variant == 4) object->setProperty("builtin", "Trim");
                ProcessGraph intact; const auto before = juce::JSON::toString(intact.session());
                check("malformed sidechain semantics rejected before graph adoption " + juce::String(variant),
                    intact.loadSession(invalid,sidechainLibrary).isNotEmpty() && juce::JSON::toString(intact.session()) == before);
            }
            ProcessGraph copied;
            const bool ok = copied.loadSession(saved,sidechainLibrary).isEmpty() && copied.duplicateLane(0,sidechainLibrary).isEmpty();
            check("copying a missing sidechain lane retains opt-in metadata with fresh machine identity", ok
                && copied.lanes.size() == 2 && copied.lanes[1]->slots[0]->externalSidechain
                && copied.lanes[1]->slots[0]->instanceId != id && copied.routingConnections() == edges
                && copied.session()["requiredFeatures"].getArray()->contains(juce::var("external-sidechain-v1")));
            if (ok)
            {
                const auto moved = copied.lanes[1]->slots[0]->instanceId;
                check("moving a sidechain slot preserves its explicit opt-in and ID", copied.transferSlot(1,0,0).isEmpty()
                    && copied.lanes[0]->slots.back()->externalSidechain && copied.lanes[0]->slots.back()->instanceId == moved
                    && copied.routingConnections() == edges);
            }
        }
        ProcessGraph legacy, roundTrip;
        legacy.lanes[0]->slots.push_back(sidechainLibrary.builtin("Trim"));
        const auto old = legacy.session();
        check("old session with absent sidechain field remains disabled without a new feature", !old["lanes"][0]["slots"][0].hasProperty("externalSidechain")
            && roundTrip.loadSession(old,sidechainLibrary).isEmpty() && !roundTrip.lanes[0]->slots[0]->externalSidechain
            && roundTrip.routingEndpoints()[1].inputPorts == 1);
        auto candidate = std::make_unique<Slot>(); candidate->description = source.lanes[0]->slots[0]->description;
        candidate->identity = source.lanes[0]->slots[0]->identity.clone(); candidate->locator = source.lanes[0]->slots[0]->locator.clone();
        candidate->missingState = source.lanes[0]->slots[0]->missingState; candidate->externalSidechain = true;
        const auto preview = legacy.previewSlotEdit(0,0,*candidate,&error);
        check("sidechain replacement preview updates required feature before persistence", error.isEmpty() && preview.isObject()
            && bool(preview["lanes"][0]["slots"][0]["externalSidechain"])
            && preview["requiredFeatures"].getArray()->contains(juce::var("external-sidechain-v1"))
            && !legacy.lanes[0]->slots[0]->externalSidechain);
    }
    {
        PluginLibrary library; ProcessGraph source, restored;
        auto missing = std::make_unique<Slot>();
        missing->description.name = "Retained CLAP sidechain";
        missing->description.pluginFormatName = "CLAP";
        missing->description.fileOrIdentifier = "unavailable-sidechain.clap";
        missing->identity = session::identity("CLAP","clap-id","org.aura.missing.clap-sidechain");
        missing->locator = session::locator("unavailable-platform",missing->description.fileOrIdentifier,"");
        missing->externalSidechain = true; missing->missingState.replaceAll("CLAPSCSTATE",11);
        const auto id = missing->instanceId; source.lanes[0]->slots.push_back(std::move(missing));
        std::vector<Route> edges; pair(edges,ProcessGraph::inputMachineId,id);
        pair(edges,ProcessGraph::inputMachineId,id,1); pair(edges,id,ProcessGraph::outputMachineId);
        juce::String error;
        const bool routed = source.setRoutingConnections(edges).isEmpty();
        const auto saved = source.session(&error);
        const bool loaded = routed && error.isEmpty() && restored.loadSession(saved,library).isEmpty();
        check("missing CLAP retains explicit stereo detector port opaque state and cables", loaded
            && restored.hasMissing() && restored.lanes[0]->slots[0]->externalSidechain
            && restored.routingEndpoints()[1].inputPorts == 2 && restored.routingConnections() == edges
            && restored.lanes[0]->slots[0]->missingState == source.lanes[0]->slots[0]->missingState
            && saved["requiredFeatures"].getArray()->contains(juce::var("external-sidechain-v1")));
        check("missing enabled CLAP detector refuses main-only preparation", loaded
            && restored.prepare(48000,64).isNotEmpty()); restored.release();
    }
    PluginLibrary library;ProcessGraph graph;graph.protection=false;graph.addLane();
    graph.lanes[0]->slots.push_back(library.builtin("Warmth"));
    graph.lanes[0]->slots.push_back(library.builtin("Trim"));
    graph.lanes[1]->slots.push_back(library.builtin("Trim"));
    graph.master.slots.push_back(library.builtin("Warmth"));
    amount(*graph.lanes[0]->slots[0],2);amount(*graph.lanes[0]->slots[1],-6);amount(*graph.lanes[1]->slots[0],-12);amount(*graph.master.slots[0],1.5f);
    const auto a=graph.lanes[0]->slots[0]->instanceId,b=graph.lanes[0]->slots[1]->instanceId;
    const auto c=graph.lanes[1]->slots[0]->instanceId,d=graph.master.slots[0]->instanceId,mix=graph.lanes[0]->instanceId;
    auto* original=graph.lanes[0]->slots[0]->processor.get();
    const auto legacy=graph.session();
    check("legacy serializer retains schema2 and stable machine IDs",int(legacy["schema"])==2&&legacy["routing"].isVoid()
        &&legacy["lanes"][0]["slots"][0]["instanceId"].toString()==a&&graph.session()["lanes"][0]["slots"][0]["instanceId"].toString()==a);
    std::vector<Route> routes;pair(routes,ProcessGraph::inputMachineId,a);pair(routes,a,b);pair(routes,a,c);
    pair(routes,b,mix,0);pair(routes,c,mix,7);pair(routes,mix,d);pair(routes,d,ProcessGraph::outputMachineId);
    check("adopt actual shared nonlinear fanout through explicit submixer input7",graph.setRoutingConnections(routes).isEmpty()&&graph.hasExplicitRouting());
    const float gain=juce::Decibels::decibelsToGain(-6.0f)+juce::Decibels::decibelsToGain(-12.0f);
    const float expectedLeft=warmth(warmth(.3f,2)*gain,1.5f),expectedRight=warmth(warmth(-.2f,2)*gain,1.5f);
    check("production PCM executes shared effect before fanout and downstream nonlinear effect",graph.prepare(48000,256).isEmpty()
        &&graph.pdcLatency==0&&constantPcm(graph,.3f,-.2f,expectedLeft,expectedRight));
    const auto busy=graph.setRoutingConnections({});
    check("prepared resource owner refuses topology adoption",busy.isNotEmpty()&&graph.routingConnections()==routes);
    graph.stop();const auto document=graph.session();
    ProcessGraph restored;
    check("schema3 save/load routes feed actual production PCM",int(document["schema"])==3&&session::shape(document)
        &&restored.loadSession(document,library).isEmpty()&&restored.hasExplicitRouting()&&restored.routingConnections()==routes
        &&restored.lanes[0]->slots[0]->instanceId==a&&restored.prepare(48000,256).isEmpty()
        &&constantPcm(restored,.3f,-.2f,expectedLeft,expectedRight));restored.stop();
    const auto before=juce::JSON::toString(graph.session(),true);
    check("cyclic edit retains real processors and document",graph.setRoutingConnections({{a,0,b,0},{b,0,a,0}}).isNotEmpty()
        &&graph.lanes[0]->slots[0]->processor.get()==original&&juce::JSON::toString(graph.session(),true)==before);
    check("occupied L socket edit retains document",graph.setRoutingConnections({{ProcessGraph::inputMachineId,0,a,0},{ProcessGraph::inputMachineId,1,a,0}}).isNotEmpty()
        &&juce::JSON::toString(graph.session(),true)==before);
    check("unknown machine endpoint edit retains document",graph.setRoutingConnections({{"absent",0,a,0}}).isNotEmpty()
        &&juce::JSON::toString(graph.session(),true)==before);
    auto damaged=document.clone();damaged["lanes"][1]["slots"][0].getDynamicObject()->setProperty("instanceId",a);
    check("duplicate persisted instance IDs rejected before graph adoption",graph.loadSession(damaged,library).isNotEmpty()
        &&graph.lanes[0]->slots[0]->processor.get()==original&&juce::JSON::toString(graph.session(),true)==before);
    damaged=document.clone();damaged["lanes"][0].getDynamicObject()->removeProperty("instanceId");
    check("schema3 missing machine ID rejected without implicit repair",graph.loadSession(damaged,library).isNotEmpty()
        &&juce::JSON::toString(graph.session(),true)==before);
    damaged=document.clone();damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("instanceId","invalid id");
    check("invalid persisted machine ID rejected without changing processor ownership",graph.loadSession(damaged,library).isNotEmpty()
        &&graph.lanes[0]->slots[0]->processor.get()==original&&juce::JSON::toString(graph.session(),true)==before);
    damaged=document.clone();damaged.getDynamicObject()->setProperty("schema",2);
    check("schema2 cannot quietly interpret schema3 routing",graph.loadSession(damaged,library).isNotEmpty()
        &&juce::JSON::toString(graph.session(),true)==before);
    check("storage transfer preserves machine cables",graph.transferSlot(0,1,-1).isEmpty()&&graph.master.slots.back()->instanceId==b
        &&graph.routingConnections()==routes&&graph.prepare(48000,256).isEmpty()&&constantPcm(graph,.3f,-.2f,expectedLeft,expectedRight));graph.stop();
    std::swap(graph.master.slots[0],graph.master.slots[1]);
    check("physical storage reorder does not regenerate explicit processing order",graph.routingConnections()==routes
        &&graph.prepare(48000,256).isEmpty()&&constantPcm(graph,.3f,-.2f,expectedLeft,expectedRight));graph.stop();
    const auto duplicateBefore=graph.routingConnections();
    check("duplicated machines receive new IDs and stay unconnected",graph.duplicateLane(0,library).isEmpty()
        &&graph.lanes.back()->instanceId!=mix&&graph.lanes.back()->slots[0]->instanceId!=a&&graph.lanes.back()->mute
        &&graph.routingConnections()==duplicateBefore&&graph.validateRoutingConnections(duplicateBefore).isEmpty());
    auto replacement=library.builtin("Trim");juce::String error;
    const auto preview=graph.previewSlotEdit(0,0,*replacement,&error);
    check("replacement preview inherits machine ID and preserves persisted cable endpoints",error.isEmpty()&&preview.isObject()
        &&replacement->instanceId==a&&preview["lanes"][0]["slots"][0]["instanceId"].toString()==a);
    {
        auto missing=document.clone();auto slot=missing["lanes"][0]["slots"][0];
        const uint8_t bytes[]{1,4,7,9};const auto state=juce::MemoryBlock(bytes,sizeof(bytes)).toBase64Encoding();
        slot.getDynamicObject()->setProperty("builtin","future-routed-machine");slot["identity"].getDynamicObject()->setProperty("value","future-routed-machine");
        slot.getDynamicObject()->setProperty("state",state);slot.getDynamicObject()->setProperty("futureSlot","retained");
        missing["routing"].getDynamicObject()->setProperty("futureRouting","retained");
        (*missing["routing"]["connections"].getArray())[0].getDynamicObject()->setProperty("futureCable","retained");
        ProcessGraph unavailable;const auto loaded=unavailable.loadSession(missing,library);const auto saved=unavailable.session(&error);
        check("missing opaque state and routing extensions survive schema3 round trip",loaded.isEmpty()&&error.isEmpty()&&unavailable.hasMissing()
            &&saved["lanes"][0]["slots"][0]["instanceId"].toString()==a&&saved["lanes"][0]["slots"][0]["state"].toString()==state
            &&saved["lanes"][0]["slots"][0]["futureSlot"].toString()=="retained"&&saved["routing"]["futureRouting"].toString()=="retained"
            &&saved["routing"]["connections"][0]["futureCable"].toString()=="retained"&&unavailable.prepare(48000,256).isNotEmpty());
    }
    graph.lanes[0]->slots.erase(graph.lanes[0]->slots.begin());
    const auto reconciled=graph.reconcileRoutingAfterStructureEdit();
    bool incident=false;for(const auto& route:graph.routingConnections()) incident|=route.source==a||route.destination==a;
    check("deletion removes only incident cables without inventing a replacement route",reconciled.isEmpty()&&!incident
        &&graph.prepare(48000,256).isEmpty()&&constantPcm(graph,.3f,-.2f,0,0));graph.stop();
    check("individual production R cable feeds L and unplugged R is silence",graph.setRoutingConnections({{ProcessGraph::inputMachineId,1,ProcessGraph::outputMachineId,0}}).isEmpty()
        &&graph.prepare(48000,256).isEmpty()&&constantPcm(graph,.3f,-.2f,-.2f,0));graph.stop();
    {
        ProcessGraph delay;delay.protection=false;
        delay.lanes[0]->slots.push_back(library.builtin("Trim"));delay.lanes[0]->slots.push_back(library.builtin("Trim"));
        auto first=std::make_unique<RoutedDelay>(3),second=std::make_unique<RoutedDelay>(11);
        auto* firstPointer=first.get();auto* secondPointer=second.get();
        delay.lanes[0]->slots[0]->processor=std::move(first);delay.lanes[0]->slots[1]->processor=std::move(second);
        const auto one=delay.lanes[0]->slots[0]->instanceId,two=delay.lanes[0]->slots[1]->instanceId,lane=delay.lanes[0]->instanceId;
        std::vector<Route> edges;pair(edges,ProcessGraph::inputMachineId,one);pair(edges,ProcessGraph::inputMachineId,two);
        pair(edges,one,lane,0);pair(edges,two,lane,1);pair(edges,lane,ProcessGraph::outputMachineId);
        bool valid=delay.setRoutingConnections(edges).isEmpty()&&delay.prepare(48000,256).isEmpty()&&delay.pdcLatency==11;
        juce::AudioBuffer<float> input(2,17),output(2,17);input.clear();input.setSample(0,0,.25f);input.setSample(1,0,-.5f);
        delay.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,17);
        for(int i=0;i<17;++i) valid&=output.getSample(0,i)==(i==11?.5f:0)&&output.getSample(1,i)==(i==11?-1.0f:0);
        check("production path PDC follows parallel route rather than slot storage sum",valid&&firstPointer->calls==1&&secondPointer->calls==1
            &&delay.preparedInputHistory().warmupCoverageSamples==11);delay.stop();
    }
    {
        ProcessGraph active;active.protection=false;
        active.lanes[0]->slots.push_back(library.builtin("Trim"));active.lanes[0]->slots.push_back(library.builtin("Trim"));
        auto orphan=std::make_unique<RoutedDelay>(ProcessGraph::maxLatency),audible=std::make_unique<RoutedDelay>(3);
        auto* orphanPointer=orphan.get();auto* audiblePointer=audible.get();
        active.lanes[0]->slots[0]->processor=std::move(orphan);active.lanes[0]->slots[1]->processor=std::move(audible);
        active.lanes[0]->slots[1]->bypass=true;
        const auto idle=active.lanes[0]->slots[0]->instanceId,connected=active.lanes[0]->slots[1]->instanceId;
        std::vector<Route> edges;pair(edges,ProcessGraph::inputMachineId,idle);
        pair(edges,idle,active.lanes[0]->instanceId);
        pair(edges,ProcessGraph::inputMachineId,connected);pair(edges,connected,ProcessGraph::outputMachineId);
        active.lanes[0]->peak=.8f;active.lanes[0]->slots[0]->nodePeak=.6f;
        bool valid=active.setRoutingConnections(edges).isEmpty()&&active.prepare(48000,256).isEmpty()&&active.pdcLatency==3;
        juce::AudioBuffer<float> input(2,17),output(2,17);input.clear();input.setSample(0,0,.25f);input.setSample(1,0,-.5f);
        active.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,17);
        for(int i=0;i<17;++i) valid&=output.getSample(0,i)==(i==3?.25f:0)&&output.getSample(1,i)==(i==3?-.5f:0);
        check("real inactive high-latency plugin is prepared but receives no audio callback",valid&&orphanPointer->prepares==1
            &&orphanPointer->calls==0&&audiblePointer->prepares==1&&audiblePointer->calls==1);
        check("audible bypass retains callback and PDC while inactive machine latency is excluded",valid&&audiblePointer->calls==1
            &&active.preparedInputHistory().warmupCoverageSamples==3);
        check("inactive branch and plugin meters clear at preparation and stay zero",valid&&active.lanes[0]->peak.load()==0
            &&active.lanes[0]->slots[0]->nodePeak.load()==0);
        check("inactive mixer retains complete-route latency metadata while audible PDC stays separate",valid
            &&active.lanes[0]->latency==ProcessGraph::maxLatency&&active.pdcLatency==3);active.stop();
    }
    {
        ProcessGraph generator;generator.protection=false;
        generator.lanes[0]->slots.push_back(library.builtin("Trim"));generator.lanes[0]->slots.push_back(library.builtin("Trim"));
        auto source=std::make_unique<RoutedGenerator>();auto downstream=std::make_unique<RoutedDelay>(3);
        auto* sourcePointer=source.get();auto* downstreamPointer=downstream.get();
        generator.lanes[0]->slots[0]->processor=std::move(source);generator.lanes[0]->slots[1]->processor=std::move(downstream);
        const auto one=generator.lanes[0]->slots[0]->instanceId,two=generator.lanes[0]->slots[1]->instanceId;
        std::vector<Route> edges;pair(edges,one,two);pair(edges,two,generator.lanes[0]->instanceId);
        pair(edges,generator.lanes[0]->instanceId,ProcessGraph::outputMachineId);
        bool valid=generator.setRoutingConnections(edges).isEmpty()&&generator.prepare(48000,256).isEmpty()&&generator.pdcLatency==3;
        juce::AudioBuffer<float> input(2,17),output(2,17);input.clear();
        generator.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,17);
        for(int i=0;i<17;++i) valid&=output.getSample(0,i)==(i>=3?.125f:0)&&output.getSample(1,i)==(i>=3?-.25f:0);
        check("real generator and downstream plugin with no INPUT path produce delayed stereo output",valid
            &&sourcePointer->silentInputs&&sourcePointer->calls==1&&downstreamPointer->calls==1
            &&generator.lanes[0]->peak.load()==.25f);generator.stop();
        generator.lanes[0]->mute=true;
        valid=generator.prepare(48000,256).isEmpty()&&constantPcm(generator,0,0,0,0);
        check("muting audible generator branch preserves its plugin callbacks",valid&&sourcePointer->calls==1&&downstreamPointer->calls==1);
        generator.stop();
    }
    {
        ProcessGraph spectralGraph;spectralGraph.protection=false;
        spectralGraph.lanes[0]->slots.push_back(library.builtin("spectral-resonance"));
        spectralGraph.lanes[0]->slots.push_back(library.builtin("Warmth"));
        auto* spectral=dynamic_cast<SpectralProcessor*>(spectralGraph.lanes[0]->slots[0]->processor.get());
        const auto spectralId=spectralGraph.lanes[0]->slots[0]->instanceId,audibleId=spectralGraph.lanes[0]->slots[1]->instanceId;
        std::vector<Route> edges;pair(edges,ProcessGraph::inputMachineId,spectralId);
        pair(edges,ProcessGraph::inputMachineId,audibleId);pair(edges,audibleId,ProcessGraph::outputMachineId);
        bool valid=spectral&&spectralGraph.setRoutingConnections(edges).isEmpty()&&spectralGraph.prepare(48000,256).isEmpty()
            &&spectral->isPrepared()&&spectralGraph.pdcLatency==0;
        juce::AudioBuffer<float> input(2,ProcessGraph::maxFrames),output(2,ProcessGraph::maxFrames);
        for(int i=0;i<ProcessGraph::maxFrames;++i){input.setSample(0,i,.25f);input.setSample(1,i,-.5f);}
        const auto displayBefore=spectral?spectral->reductionDisplay().frames:0;
        spectralGraph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,ProcessGraph::maxFrames);
        check("inactive actual Spectral Resonance does not advance its FFT display frames",valid&&displayBefore==0
            &&spectral->reductionDisplay().frames==0&&spectralGraph.lanes[0]->slots[0]->nodePeak.load()==0);
        check("inactive DSP with unknown input history cannot contaminate audible finite history",valid
            &&spectralGraph.preparedInputHistory().kind==PreparedInputHistory::Kind::finite
            &&spectralGraph.preparedInputHistory().samples==0&&spectralGraph.preparedInputHistory().warmupCoverageSamples==0);
        spectralGraph.stop();edges.clear();pair(edges,ProcessGraph::inputMachineId,spectralId);pair(edges,spectralId,ProcessGraph::outputMachineId);
        valid=spectral&&spectralGraph.setRoutingConnections(edges).isEmpty()&&spectralGraph.prepare(48000,256).isEmpty()
            &&spectralGraph.lanes[0]->slots[0]->processor.get()==spectral&&spectralGraph.pdcLatency==spectral->measuredLatencySamples();
        spectralGraph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,ProcessGraph::maxFrames);
        check("reconnected actual Spectral Resonance advances frames and restores unknown history",valid
            &&spectral->reductionDisplay().frames>0&&spectralGraph.preparedInputHistory().kind==PreparedInputHistory::Kind::unknown);
        spectralGraph.stop();
    }
    {
        ProcessGraph soloGraph;soloGraph.protection=false;
        soloGraph.addLane();
        auto& audible=*soloGraph.lanes[0];auto& idle=*soloGraph.lanes[1];idle.solo=true;idle.gainDb=-6.020599913f;
        std::vector<Route> edges;pair(edges,ProcessGraph::inputMachineId,audible.instanceId);
        pair(edges,audible.instanceId,ProcessGraph::sumMachineId);
        pair(edges,ProcessGraph::sumMachineId,ProcessGraph::outputMachineId);
        const auto settled=[&](float left,float right)
        {
            juce::AudioBuffer<float> in(2,2048),out(2,2048);
            for(int c=0;c<2;++c) for(int n=0;n<2048;++n) in.setSample(c,n,c==0?.25f:-.5f);
            soloGraph.process(in.getArrayOfReadPointers(),2,out.getArrayOfWritePointers(),2,2048);
            return constantPcm(soloGraph,.25f,-.5f,left,right);
        };
        bool valid=soloGraph.setRoutingConnections(edges).isEmpty()&&soloGraph.prepare(48000,256).isEmpty();
        check("output-disconnected SOLO cannot silence a connected strip",valid&&constantPcm(soloGraph,.25f,-.5f,.25f,-.5f)&&idle.solo.load());
        idle.solo=false;valid=constantPcm(soloGraph,.25f,-.5f,.25f,-.5f);idle.solo=true;
        check("toggling inactive SOLO while processing leaves output unchanged",valid&&constantPcm(soloGraph,.25f,-.5f,.25f,-.5f));
        soloGraph.stop();pair(edges,ProcessGraph::inputMachineId,idle.instanceId);
        pair(edges,idle.instanceId,ProcessGraph::sumMachineId,1);
        valid=soloGraph.setRoutingConnections(edges).isEmpty()&&soloGraph.prepare(48000,256).isEmpty();
        check("reconnecting retained SOLO selects its strip in the audible graph",valid&&settled(.125f,-.25f));
        idle.solo=false;
        check("connected SOLO can be released live to restore both sends",settled(.375f,-.75f));
        idle.solo=true;
        check("connected SOLO can be engaged live without rebuilding",settled(.125f,-.25f));
        soloGraph.stop();edges.clear();pair(edges,ProcessGraph::inputMachineId,audible.instanceId);
        pair(edges,audible.instanceId,ProcessGraph::sumMachineId);
        pair(edges,ProcessGraph::sumMachineId,ProcessGraph::outputMachineId);
        valid=soloGraph.setRoutingConnections(edges).isEmpty()&&soloGraph.prepare(48000,256).isEmpty();
        check("disconnecting retained SOLO rebuilds the prepared participant set",valid&&constantPcm(soloGraph,.25f,-.5f,.25f,-.5f)&&idle.solo.load());
        soloGraph.stop();
    }
    {
        ProcessGraph history;history.protection=false;
        history.lanes[0]->slots.push_back(library.builtin("channel-alignment"));history.lanes[0]->slots.push_back(library.builtin("channel-alignment"));
        std::vector<Route> edges;pair(edges,ProcessGraph::inputMachineId,history.lanes[0]->slots[0]->instanceId);
        pair(edges,history.lanes[0]->slots[0]->instanceId,ProcessGraph::outputMachineId);
        const bool valid=history.setRoutingConnections(edges).isEmpty()&&history.prepare(48000,256).isEmpty();
        check("finite prepared history follows actual connected route rather than stored serial slots",valid
            &&history.preparedInputHistory().kind==PreparedInputHistory::Kind::finite&&history.preparedInputHistory().samples==960);history.stop();
    }
    {
        ProcessGraph recovery; recovery.protection = false;
        recovery.lanes[0]->slots.push_back(library.builtin("Trim"));
        amount(*recovery.lanes[0]->slots[0], -6);
        auto* effect = recovery.lanes[0]->slots[0]->processor.get();
        const auto id = recovery.lanes[0]->slots[0]->instanceId;
        std::vector<Route> direct; pair(direct, ProcessGraph::inputMachineId, ProcessGraph::outputMachineId);
        recovery.setRoutingConnections(direct);
        const auto manual = recovery.session();
        check("automatic wiring cannot mutate a prepared graph", recovery.prepare(48000,64).isEmpty()
            && recovery.restoreAutomaticRouting().isNotEmpty() && recovery.hasExplicitRouting()
            && recovery.routingConnections() == direct);
        recovery.stop();
        recovery.lanes[0]->outputConnected = false;
        const auto parameter = effect->getParameters()[0]->getValue();
        check("automatic wiring retains effect identity and settings while reconnecting the branch", recovery.restoreAutomaticRouting().isEmpty()
            && !recovery.hasExplicitRouting() && int(recovery.session()["schema"]) == 2 && recovery.session()["routing"].isVoid()
            && recovery.lanes[0]->outputConnected && recovery.lanes[0]->slots[0]->processor.get() == effect
            && recovery.lanes[0]->slots[0]->instanceId == id && effect->getParameters()[0]->getValue() == parameter);
        const float gain = juce::Decibels::decibelsToGain(-6.0f);
        check("restored automatic wiring runs the original effect in production PCM", recovery.prepare(48000,64).isEmpty()
            && constantPcm(recovery,.3f,-.2f,.3f*gain,-.2f*gain)); recovery.stop();
        check("restoring prior manual document recovers exact mono connections", recovery.loadSession(manual,library).isEmpty()
            && recovery.hasExplicitRouting() && recovery.routingConnections() == direct);
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);result->setProperty("cases",juce::var(cases));
    result->setProperty("claimLimit","Offline persisted arbitrary stereo production routing; not GUI gestures, physical stream, dynamic-latency seamless switching, realtime cost or audio-quality qualification.");
    return juce::var(result);
}
}
