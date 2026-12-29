#include "audio/MatrixIrProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/SpatialIr.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace aura {
namespace {
using Stereo=std::array<std::vector<float>,2>;
IrAsset fixture(uint32_t rate,size_t n=17){IrAsset a;a.sourceRate=rate;a.metadata={"test matrix","no source-file access","synthetic fixture"};for(auto& p:a.matrix)p.resize(n);a.matrix[0][0]=.7f;a.matrix[1][2]=.13f;a.matrix[2][3]=-.11f;a.matrix[3][1]=.55f;return a;}
std::unique_ptr<Slot> insert(PluginLibrary& library,const IrAsset& a){auto s=library.builtin("matrix-ir");auto* p=dynamic_cast<MatrixIrProcessor*>(s->processor.get());std::string error;if(!p||!p->setOriginalAsset(a,error))throw std::runtime_error("configured fixture creation");return s;}
Stereo delayed(const Stereo& x,size_t d){Stereo y;for(size_t c=0;c<2;++c){y[c].resize(x[c].size());for(size_t j=d;j<y[c].size();++j)y[c][j]=x[c][j-d];}return y;}
Stereo direct(const Stereo& x,const MatrixConvolver::Matrix& h){Stereo y;for(auto& c:y)c.resize(x[0].size());for(size_t j=256;j<x[0].size();++j){const size_t t=j-256;double l=0,r=0;for(size_t k=0;k<h[0].size()&&k<=t;++k){l+=double(h[0][k])*x[0][t-k]+double(h[1][k])*x[1][t-k];r+=double(h[2][k])*x[0][t-k]+double(h[3][k])*x[1][t-k];}y[0][j]=float(l);y[1][j]=float(r);}return y;}
}
juce::var runMatrixIrGraphTests(){
    juce::Array<juce::var> cases;int failed=0;double worst=0,worstRms=0;
    auto check=[&](const juce::String& name,bool ok){auto* o=new juce::DynamicObject();o->setProperty("name",name);o->setProperty("passed",ok);cases.add(juce::var(o));failed+=!ok;};
    PluginLibrary library;const auto* descriptor=PluginLibrary::findBuiltin("matrix-ir");
    check("registry logical version requires prior asset",descriptor&&descriptor->version==1&&descriptor->requiresAsset&&!PluginLibrary::findBuiltin("matrix-ir",2));
    ProcessGraph empty;empty.lanes[0]->slots.push_back(library.builtin("matrix-ir"));juce::String error;
    check("unconfigured registry processor cannot become silent prepared graph",empty.prepare(48000,256).contains("Matrix IR"));
    check("unconfigured fresh graph capture rejects historical bytes",empty.session(&error).isVoid()&&error.contains("Matrix IR state capture failed"));
    for(uint32_t source:{44100u,48000u,96000u})for(uint32_t engine:{44100u,48000u,96000u})for(int mode=0;mode<6;++mode){
        const auto a=fixture(source);IrResampler::Result converted;std::string diagnostic;
        const bool conversion=IrResampler::convert(a.matrix,source,engine,converted,diagnostic);check("qualified SRC wiring available",conversion);if(!conversion)continue;
        const size_t latency=256+converted.additionalLatencySamples,total=2*(latency+converted.matrix[0].size())+79;
        ProcessGraph graph;graph.protection=false;
        if(mode==3)graph.master.slots.push_back(insert(library,a));else graph.lanes[0]->slots.push_back(insert(library,a));
        if(mode==1)graph.lanes[0]->slots.push_back(insert(library,a));
        if(mode==2)graph.addLane();
        if(mode==4)graph.lanes[0]->slots[0]->bypass=true;
        if(mode==5)graph.master.slots.push_back(insert(library,a));
        const auto label=juce::String(source)+"/"+juce::String(engine)+"/mode"+juce::String(mode);
        const auto document=graph.session(&error);check("original graph document captured "+label,!document.isVoid()&&error.isEmpty());
        ProcessGraph restored;check("registry restores embedded original "+label,restored.loadSession(document,library).isEmpty()&&!restored.hasMissing());
        check("restored matrix graph PDC "+label,restored.prepare(engine,256).isEmpty()&&restored.pdcLatency==int((mode==1||mode==5?2:1)*latency));
        Stereo input;for(auto& c:input)c.resize(total);for(size_t j=0;j<79;++j){input[0][j]=float(.05*std::sin(.29*j)+.013);input[1][j]=float(.04*std::cos(.33*j)-.011);}
        Stereo expected=mode==4?delayed(input,latency):direct(input,converted.matrix);
        if(mode==1||mode==5)expected=direct(expected,converted.matrix);
        if(mode==2){const auto dry=delayed(input,latency);for(size_t c=0;c<2;++c)for(size_t j=0;j<total;++j)expected[c][j]+=dry[c][j];}
        Stereo output;for(auto& c:output)c.resize(total);size_t position=0,block=0;const size_t chunks[]={1,31,127,256,7,512};
        while(position<total){const size_t n=std::min(chunks[block++%6],total-position);const float* in[]={input[0].data()+position,input[1].data()+position};float* out[]={output[0].data()+position,output[1].data()+position};restored.process(in,2,out,2,int(n));position+=n;}
        double peak=0,square=0;bool finite=true;for(size_t c=0;c<2;++c)for(size_t j=0;j<total;++j){finite&=std::isfinite(output[c][j]);const double delta=double(output[c][j])-expected[c][j];peak=std::max(peak,std::abs(delta));square+=delta*delta;}
        const double rms=std::sqrt(square/(2*total));worst=std::max(worst,peak);worstRms=std::max(worstRms,rms);
        check("serial parallel master bypass direct PCM "+label,finite&&peak<=1e-5&&rms<=1e-6);
        restored.stop();const auto after=restored.session(&error);const auto lane=mode==3?document["master"]:document["lanes"][0];const auto savedLane=mode==3?after["master"]:after["lanes"][0];
        check("graph reprepare preserves original AIR bytes "+label,error.isEmpty()&&lane["slots"][0]["state"].toString()==savedLane["slots"][0]["state"].toString());
    }
    {
        IrAsset explicitThirty; std::string diagnostic;
        const auto legacyThirty = makeKemarStereoIr();
        auto oldProcessor = std::make_unique<MatrixIrProcessor>();
        auto selectedProcessor = std::make_unique<MatrixIrProcessor>();
        juce::MemoryBlock oldBytes, selectedBytes;
        bool ready = makeKemarStereoIr(30, explicitThirty, diagnostic)
            && oldProcessor->setOriginalAsset(legacyThirty, diagnostic)
            && selectedProcessor->setOriginalAsset(explicitThirty, diagnostic);
        oldProcessor->getStateInformation(oldBytes); selectedProcessor->getStateInformation(selectedBytes);
        check("30 degree selection preserves original full-wet processor AIR1 bytes", ready
            && oldProcessor->stateSaveSucceeded() && selectedProcessor->stateSaveSucceeded() && oldBytes == selectedBytes);
        for (const int angle : kemarSpeakerAngles) for (const uint32_t engine : {48000u, 96000u})
        {
            IrAsset selected;
            const bool constructed = makeKemarStereoIr(angle, selected, diagnostic);
            const auto label = juce::String(angle) + " degrees / " + juce::String(engine);
            ProcessGraph authored;
            if (constructed) authored.lanes[0]->slots.push_back(insert(library, selected));
            auto* authoredProcessor = !authored.lanes[0]->slots.empty()
                ? dynamic_cast<MatrixIrProcessor*>(authored.lanes[0]->slots[0]->processor.get()) : nullptr;
            const bool configured = authoredProcessor && authoredProcessor->setParameterPlain("mix", 37);
            authored.protection = false;
            const auto document = authored.session(&error);
            const auto state = document["lanes"][0]["slots"][0]["state"].toString();
            juce::MemoryBlock bytes; const bool decodedState = bytes.fromBase64Encoding(state);
            ProcessGraph restored;
            const bool loaded = configured && !document.isVoid() && error.isEmpty()
                && restored.loadSession(document, library).isEmpty() && !restored.hasMissing();
            auto* processor = loaded ? dynamic_cast<MatrixIrProcessor*>(restored.lanes[0]->slots[0]->processor.get()) : nullptr;
            check("angle and Mix reopen through existing MIR1 graph state " + label, loaded && processor
                && decodedState && bytes.getSize() > 8 && std::memcmp(bytes.getData(), "MIR1", 4) == 0
                && processor->wetMixPercent() == 37 && recallKemarSpeakerAngle(processor->originalAsset()) == angle
                && processor->originalAsset().matrix == selected.matrix);
            IrResampler::Result converted, baseline;
            const bool convertedOk = constructed && IrResampler::convert(selected.matrix, 44100, engine, converted, diagnostic)
                && IrResampler::convert(legacyThirty.matrix, 44100, engine, baseline, diagnostic);
            const bool prepared = loaded && restored.prepare(engine, 256).isEmpty();
            const size_t latency = 256 + converted.additionalLatencySamples;
            check("measured angle uses the same rate-derived PDC as legacy30 " + label, convertedOk && prepared
                && converted.additionalLatencySamples == baseline.additionalLatencySamples
                && restored.pdcLatency == int(latency) && processor && processor->isPrepared()
                && processor->preparedSampleRate() == engine);
            if (prepared && convertedOk)
            {
                const size_t total = latency + converted.matrix[0].size() + 79;
                Stereo input, output; for (auto& path : input) path.resize(total); for (auto& path : output) path.resize(total);
                input[0][0] = .01f; input[1][17] = -.02f;
                auto expected = direct(input, converted.matrix); const auto dry = delayed(input, latency);
                for (size_t ch=0;ch<2;++ch) for (size_t n=0;n<total;++n)
                    expected[ch][n] = .37f * expected[ch][n] + .63f * dry[ch][n];
                const size_t chunks[]{1, 31, 127, 256, 7}; size_t position = 0, block = 0;
                while (position < total)
                {
                    const size_t count = std::min(chunks[block++ % 5], total - position);
                    const float* in[]{input[0].data()+position, input[1].data()+position};
                    float* out[]{output[0].data()+position, output[1].data()+position};
                    restored.process(in, 2, out, 2, int(count)); position += count;
                }
                double peak = 0; bool finite = true;
                for (size_t ch=0;ch<2;++ch) for (size_t n=0;n<total;++n)
                {
                    finite &= std::isfinite(output[ch][n]);
                    peak = std::max(peak, std::abs(double(output[ch][n])-expected[ch][n]));
                }
                check("reopened measured-angle Mix renders aligned dry plus original response " + label, finite && peak <= 1e-5);
                restored.stop(); const auto after = restored.session(&error);
                check("angle reprepare preserves exact original MIR1 state " + label,
                    error.isEmpty() && after["lanes"][0]["slots"][0]["state"].toString() == state);
            }
        }
    }
    ProcessGraph donor;donor.lanes[0]->slots.push_back(insert(library,fixture(48000)));const auto original=donor.session(&error);const auto originalState=original["lanes"][0]["slots"][0]["state"].toString();
    for(int variant=0;variant<7;++variant){auto bad=original.clone();auto node=bad["lanes"][0]["slots"][0];juce::MemoryBlock bytes;bytes.fromBase64Encoding(originalState);
        if(variant==0)bytes.reset();if(variant==1)bytes.setSize(bytes.getSize()-1);if(variant==2)static_cast<uint8_t*>(bytes.getData())[3]='2';if(variant==3)static_cast<uint8_t*>(bytes.getData())[16]^=1;if(variant==4)bytes.append("x",1);
        if(variant==5)node["identity"].getDynamicObject()->setProperty("builtinVersion",2);
        if(variant==6){node["identity"].getDynamicObject()->setProperty("value","future-matrix-ir");node.getDynamicObject()->setProperty("builtin","future-matrix-ir");}
        const auto state=bytes.toBase64Encoding();node.getDynamicObject()->setProperty("state",state);node.getDynamicObject()->setProperty("futureNote","retain original recovery metadata");
        ProcessGraph missing;check("bad or unknown state becomes unavailable "+juce::String(variant),missing.loadSession(bad,library).isEmpty()&&missing.hasMissing()&&missing.prepare(48000,256).isNotEmpty());
        const auto saved=missing.session(&error);check("missing original state and extensions resave exactly "+juce::String(variant),error.isEmpty()&&saved["lanes"][0]["slots"][0]["state"].toString()==state&&saved["lanes"][0]["slots"][0]["futureNote"].toString()=="retain original recovery metadata");
    }
    ProcessGraph aggregate;auto maximum=fixture(48000,131072);for(int i=0;i<12;++i){if(i==8)aggregate.addLane();aggregate.lanes[size_t(i/8)]->slots.push_back(insert(library,maximum));}
    check("aggregate AIR session over 32MiB rejects entire fresh document",aggregate.session(&error).isVoid()&&error=="Session exceeds the 32 MiB file limit.");
    cases.getReference(cases.size()-1).getDynamicObject()->setProperty("diagnostic",error);
    aggregate.lanes[1]->slots.pop_back();
    const auto baseline=aggregate.session(&error); const auto baselineText=juce::JSON::toString(baseline);
    check("eleven maximum assets remain below session limit",baseline.isObject()&&error.isEmpty());
    auto maximumCandidate=insert(library,maximum);
    check("prospective twelfth asset rejects before publication",aggregate.previewSlotEdit(1,-1,*maximumCandidate,&error).isVoid()&&error=="Session exceeds the 32 MiB file limit.");
    check("rejected preview preserves exact original document",aggregate.lanes[1]->slots.size()==3&&juce::JSON::toString(aggregate.session())==baselineText);
    auto shortCandidate=insert(library,fixture(48000));
    auto preview=aggregate.previewSlotEdit(0,0,*shortCandidate,&error);
    check("short replacement preview is bounded and nonpublishing",preview.isObject()&&error.isEmpty()&&aggregate.lanes[0]->slots[0]->processor.get()!=shortCandidate->processor.get());
    aggregate.lanes[0]->slots[0]=std::move(shortCandidate);
    check("preview uses exact actual-save slot serialization",juce::JSON::toString(aggregate.session())==juce::JSON::toString(preview));
    // Target/health checks do not need repeated serialization of 20+ MiB.
    ProcessGraph probe; probe.lanes[0]->slots.push_back(insert(library,fixture(48000)));
    auto masterCandidate=insert(library,fixture(48000));
    preview=probe.previewSlotEdit(-1,-1,*masterCandidate,&error); probe.master.slots.push_back(std::move(masterCandidate));
    check("master insertion preview matches actual fresh save",error.isEmpty()&&juce::JSON::toString(probe.session())==juce::JSON::toString(preview));
    auto invalidCandidate=library.builtin("matrix-ir");
    check("invalid candidate fresh capture refuses preview",probe.previewSlotEdit(0,0,*invalidCandidate,&error).isVoid()&&error.contains("Matrix IR state capture failed"));
    check("invalid preview lane rejected",probe.previewSlotEdit(-2,0,*maximumCandidate,&error).isVoid()&&error=="Invalid prospective slot target.");
    check("invalid preview index rejected",probe.previewSlotEdit(0,999,*maximumCandidate,&error).isVoid()&&error=="Invalid prospective slot target.");
    for(int n=1;n<8;++n) probe.lanes[0]->slots.push_back(library.builtin("Trim"));
    check("full-chain preview append rejected",probe.previewSlotEdit(0,-1,*maximumCandidate,&error).isVoid()&&error=="Invalid prospective slot target.");
    probe.running=true;
    check("running graph flag refuses authoring preview",probe.previewSlotEdit(0,0,*maximumCandidate,&error).isVoid()&&error=="Stop the engine before previewing plugin state."); probe.running=false;
    auto* report=new juce::DynamicObject();report->setProperty("count",cases.size());report->setProperty("failed",failed);report->setProperty("cases",juce::var(cases));report->setProperty("maximumError",worst);report->setProperty("rmsError",worstRms);report->setProperty("claimLimit","In-process registry/session/graph only; no file chooser, actual worker, live capture, endpoint or long-IR handoff qualification.");return juce::var(report);
}
}
