#include "audio/MatrixIrProcessor.h"
#include "audio/PluginLibrary.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace aura {
namespace {
using Stereo = std::array<std::vector<float>, 2>;
IrAsset asset(uint32_t rate, size_t n)
{
    IrAsset a; a.sourceRate = rate; a.metadata = {"history test", "synthetic", "test"};
    for (auto& path : a.matrix) path.resize(n);
    a.matrix[0][0] = .6f; a.matrix[0][n-1] += .12f;
    a.matrix[1][n/2] = .07f; a.matrix[2][n-1] = -.09f; a.matrix[3][0] = .5f;
    return a;
}
std::unique_ptr<Slot> ir(PluginLibrary& library, const IrAsset& asset)
{
    auto slot = library.builtin("matrix-ir"); std::string error;
    if (!dynamic_cast<MatrixIrProcessor*>(slot->processor.get())->setOriginalAsset(asset, error))
        throw std::runtime_error(error);
    return slot;
}
uint64_t stored(size_t n) { return ((n + 255) / 256 + 2) * 256 - 1; }
class Opaque final : public EffectBase
{
public:
    explicit Opaque(int latency=0) { setLatencySamples(latency); }
    const juce::String getName() const override { return "Trim"; } // A label is not a capability.
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
};
void render(ProcessGraph& graph, const Stereo& input, Stereo& output, size_t begin, size_t count)
{
    const size_t sizes[] = {1, 7, 256, 17, 31}; size_t at = begin, block = 0;
    while (at < begin + count)
    {
        const size_t n = std::min(sizes[block++ % 5], begin + count - at);
        const float* in[] = {input[0].data()+at, input[1].data()+at};
        float* out[] = {output[0].data()+at, output[1].data()+at};
        graph.process(in, 2, out, 2, int(n)); at += n;
    }
}
}
juce::var runGraphHistoryTests()
{
    juce::Array<juce::var> cases, observations; int failed = 0;
    auto check = [&](const juce::String& name, bool ok)
    { auto* c=new juce::DynamicObject(); c->setProperty("name",name); c->setProperty("passed",ok); cases.add(juce::var(c)); failed+=!ok; };
    PluginLibrary library; using Kind = PreparedInputHistory::Kind;
    for (uint32_t source : {44100u,48000u,96000u}) for (uint32_t engine : {44100u,48000u,96000u})
    {
        IrResampler::Result converted; std::string error;
        const auto original = asset(source,513);
        const bool conversion = IrResampler::convert(original.matrix,source,engine,converted,error);
        check("history qualified SRC wiring",conversion); if (!conversion) continue;
        const auto h = stored(converted.matrix[0].size()); const auto l = 256 + converted.additionalLatencySamples;
        for (int mode = 0; mode < 6; ++mode)
        {
            ProcessGraph graph; graph.protection=false; uint64_t expected=h; int latency=int(l);
            if (mode==3) graph.master.slots.push_back(ir(library,original));
            else graph.lanes[0]->slots.push_back(ir(library,original));
            if (mode==1) { graph.lanes[0]->slots.push_back(ir(library,original)); expected*=2; latency*=2; }
            if (mode==5) { graph.master.slots.push_back(ir(library,original)); expected*=2; latency*=2; }
            if (mode==2)
            {
                const uint32_t otherSource=engine==96000?44100:96000;
                const auto other=asset(otherSource,13); IrResampler::Result otherConverted;
                if (!IrResampler::convert(other.matrix,otherSource,engine,otherConverted,error)) throw std::runtime_error(error);
                const auto otherL=256+otherConverted.additionalLatencySamples;
                const auto maximum=std::max(l,otherL); graph.addLane(); graph.lanes[1]->slots.push_back(ir(library,other));
                expected=std::max(h+maximum-l,stored(otherConverted.matrix[0].size())+maximum-otherL); latency=int(maximum);
            }
            if (mode==4) { graph.lanes[0]->slots[0]->bypass=true; graph.lanes[0]->mute=true; graph.addLane(); graph.lanes[1]->solo=true; }
            const auto name=juce::String(source)+"/"+juce::String(engine)+"/"+juce::String(mode);
            check("history initially unavailable "+name,graph.preparedInputHistory().kind==Kind::unprepared);
            const bool ready=graph.prepare(engine,256).isEmpty(); const auto geometry=graph.preparedInputHistory();
            check("prepared actual finite serial parallel master geometry "+name,ready&&geometry.kind==Kind::finite&&geometry.samples==expected&&geometry.warmupCoverageSamples==expected&&geometry.sampleRate==engine&&graph.pdcLatency==latency);
            graph.running=true; check("busy prepare preserves immutable history "+name,graph.prepare(engine,256).isNotEmpty()&&graph.preparedInputHistory().samples==expected); graph.running=false;
            graph.release(); check("release discards history "+name,graph.preparedInputHistory().kind==Kind::unprepared&&graph.preparedInputHistory().samples==0&&graph.preparedInputHistory().warmupCoverageSamples==0&&graph.preparedInputHistory().sampleRate==0);
        }
    }
    for (const auto& id : {"Trim","Warmth","High-pass","harmonic-color-4x","spectral-resonance"})
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin(id));
        const bool ready=graph.prepare(48000,256).isEmpty(); const bool finite=juce::String(id)=="Trim"||juce::String(id)=="Warmth";
        check("actual builtin capability "+juce::String(id),ready&&graph.preparedInputHistory().kind==(finite?Kind::finite:Kind::unknown)&&graph.preparedInputHistory().samples==0&&graph.preparedInputHistory().warmupCoverageSamples==uint64_t(graph.pdcLatency));
    }
    ProcessGraph opaque; auto fake=std::make_unique<Slot>(); fake->builtin="Trim"; fake->processor=std::make_unique<Opaque>(); opaque.lanes[0]->slots.push_back(std::move(fake));
    bool unknown=opaque.prepare(48000,256).isEmpty()&&opaque.preparedInputHistory().kind==Kind::unknown;
    float left=.2f,right=-.1f,outL=0,outR=0;const float* in[]={&left,&right};float* out[]={&outL,&outR};opaque.protection=false;opaque.process(in,2,out,2,1);
    check("opaque zero-tail name cannot grant finite capability but ordinary render works",unknown&&outL==left&&outR==right);
    ProcessGraph mixed; mixed.lanes[0]->slots.push_back(ir(library,asset(48000,513)));
    mixed.master.slots.push_back(library.builtin("High-pass"));
    check("unknown master propagates through finite lane",mixed.prepare(48000,256).isEmpty()&&mixed.preparedInputHistory().kind==Kind::unknown&&mixed.preparedInputHistory().samples==0&&mixed.preparedInputHistory().warmupCoverageSamples==stored(513));
    mixed.master.slots[0]->bypass=true; mixed.master.mute=true;
    check("bypassed muted recursive effect remains unknown",mixed.prepare(48000,256).isEmpty()&&mixed.preparedInputHistory().kind==Kind::unknown&&mixed.preparedInputHistory().warmupCoverageSamples==stored(513));
    for(int mode=0;mode<5;++mode)
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(ir(library,asset(48000,8193)));
        uint64_t expected=stored(8193);
        auto external=std::make_unique<Slot>();external->processor=std::make_unique<Opaque>(16384);
        if(mode==0) { graph.lanes[0]->slots.insert(graph.lanes[0]->slots.begin(),std::move(external)); expected+=16384; }
        if(mode==1) { graph.lanes[0]->slots.push_back(std::move(external)); expected+=16384; }
        if(mode==2) { graph.master.slots.push_back(std::move(external)); expected+=16384; }
        if(mode==3) { graph.addLane();graph.lanes[1]->slots.push_back(std::move(external));expected+=16384-256;graph.master.slots.push_back(ir(library,asset(48000,13)));expected+=stored(13); }
        if(mode==4) { graph.lanes[0]->slots.push_back(library.builtin("harmonic-color-4x")); expected+=131; }
        const bool ready=graph.prepare(48000,256).isEmpty();const auto coverage=graph.preparedInputHistory();
        check("mixed known buffer coverage without an opaque settling promise "+juce::String(mode),ready&&coverage.kind==Kind::unknown&&coverage.samples==0&&coverage.warmupCoverageSamples==expected);
    }
    {
        ProcessGraph highDelay;
        auto external=std::make_unique<Slot>();external->processor=std::make_unique<Opaque>(262144);
        highDelay.lanes[0]->slots.push_back(std::move(external));highDelay.addLane();
        const auto maximum=asset(48000,131072);
        for(int i=0;i<8;++i) { highDelay.lanes[1]->slots.push_back(ir(library,maximum));highDelay.master.slots.push_back(ir(library,maximum)); }
        const uint64_t expected=16*stored(131072)+262144-8*256;
        check("unknown high PDC retains coverage beyond the finite-only bound",highDelay.prepare(48000,256).isEmpty()&&highDelay.preparedInputHistory().kind==Kind::unknown&&highDelay.preparedInputHistory().samples==0&&highDelay.preparedInputHistory().warmupCoverageSamples==expected&&expected>2107680&&expected<=2625520);
    }
    for (int variant=0; variant<7; ++variant)
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin("Trim")); graph.prepare(48000,256);
        if (variant==0) graph.lanes.clear();
        if (variant==1) for (int j=1;j<9;++j) graph.lanes.push_back(std::make_unique<Lane>("overflow"));
        if (variant==2) for (int j=1;j<9;++j) graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        if (variant==3) for (int j=0;j<9;++j) graph.master.slots.push_back(library.builtin("Trim"));
        if (variant==4) graph.lanes.push_back(nullptr);
        if (variant==5) graph.lanes[0]->slots.push_back(nullptr);
        if (variant==6) graph.master.slots.push_back(nullptr);
        check("direct malformed topology rejects with no stale prepared history "+juce::String(variant),graph.prepare(48000,256)=="Invalid processing graph topology."&&graph.preparedInputHistory().kind==Kind::unprepared);
        graph.stop(); check("rejected malformed graph stops safely "+juce::String(variant),graph.preparedInputHistory().kind==Kind::unprepared&&!graph.running);
    }
    ProcessGraph failedGraph; failedGraph.prepare(48000,256); failedGraph.lanes[0]->slots.push_back(library.builtin("matrix-ir"));
    check("processor failure clears old history",failedGraph.prepare(48000,256).isNotEmpty()&&failedGraph.preparedInputHistory().kind==Kind::unprepared);
    ProcessGraph invalidRate; invalidRate.prepare(48000,256);
    check("NaN cannot publish prepared rate",invalidRate.prepare(std::numeric_limits<double>::quiet_NaN(),256).isNotEmpty()&&invalidRate.preparedInputHistory().kind==Kind::unprepared);
    ProcessGraph maximumDepth;
    for (int i=0;i<8;++i) maximumDepth.lanes[0]->slots.push_back(ir(library,asset(48000,13)));
    for (int i=0;i<8;++i) maximumDepth.master.slots.push_back(ir(library,asset(48000,13)));
    for (int i=1;i<8;++i) { maximumDepth.addLane(); for (int j=0;j<8;++j) maximumDepth.lanes.back()->slots.push_back(library.builtin("Trim")); }
    check("actual maximum topology uses max parallel not sum and sixteen serial slots",maximumDepth.prepare(48000,256).isEmpty()&&maximumDepth.preparedInputHistory().kind==Kind::finite&&maximumDepth.preparedInputHistory().samples==16*stored(13)&&maximumDepth.pdcLatency==4096);
    for (size_t n : {size_t{13},size_t{513},size_t{8193}}) for (int mode=0;mode<4;++mode)
    {
        ProcessGraph reference,candidate; reference.protection=candidate.protection=false;
        const auto original=asset(48000,n); reference.lanes[0]->slots.push_back(ir(library,original)); candidate.lanes[0]->slots.push_back(ir(library,original));
        uint64_t h=stored(n);
        if(mode==1)
        {
            for(auto* graph:{&reference,&candidate}) graph->lanes[0]->slots.push_back(ir(library,original));
            h*=2;
        }
        if(mode==2)
        {
            const auto other=asset(44100,13); IrResampler::Result converted; std::string error;
            if(!IrResampler::convert(other.matrix,44100,48000,converted,error)) throw std::runtime_error(error);
            for(auto* graph:{&reference,&candidate})
            { graph->addLane(); graph->lanes[1]->slots.push_back(ir(library,other)); graph->master.slots.push_back(ir(library,asset(48000,13))); }
            h=std::max(h+147,stored(converted.matrix[0].size()))+stored(13);
        }
        if(mode==3) for(auto* graph:{&reference,&candidate})
        { graph->lanes[0]->slots[0]->bypass=true; graph->lanes[0]->mute=true; }
        bool valid=reference.prepare(48000,256).isEmpty()&&candidate.prepare(48000,256).isEmpty();
        const size_t start=1024,total=start+size_t(h)+1024;
        Stereo input,whole,fresh;for(auto* buffer:{&input,&whole,&fresh})for(auto& channel:*buffer)channel.resize(total);
        for(size_t j=0;j<total;++j){input[0][j]=float(.04*std::sin(.019*j+.000017*j*j));input[1][j]=float(.025*std::cos(.031*j+.000021*j*j));}
        input[0][start-1]+=.3f; input[1][start-7]-=.2f;
        render(reference,input,whole,0,start+size_t(h)); render(candidate,input,fresh,start,size_t(h));
        if(mode==3) for(auto* graph:{&reference,&candidate})
        { graph->lanes[0]->slots[0]->bypass=false; graph->lanes[0]->mute=false; }
        render(reference,input,whole,start+size_t(h),1024); render(candidate,input,fresh,start+size_t(h),1024);
        double peak=0,square=0,early=0,outputPeak=0;bool finite=true;
        for(size_t j=start+size_t(h);j<total;++j)for(size_t c=0;c<2;++c){const auto delta=double(whole[c][j])-fresh[c][j];finite&=std::isfinite(fresh[c][j])&&std::isfinite(whole[c][j]);peak=std::max(peak,std::abs(delta));square+=delta*delta;outputPeak=std::max(outputPeak,std::abs(double(fresh[c][j])));}
        for(size_t j=start+512;j<start+size_t(h);++j)for(size_t c=0;c<2;++c)early=std::max(early,std::abs(double(whole[c][j])-fresh[c][j]));
        const double rms=std::sqrt(square/(2*1024));
        check("aligned history suffix from declared H "+juce::String(int(n))+"/"+juce::String(mode),valid&&candidate.preparedInputHistory().samples==h&&finite&&peak<=1e-5&&rms<=1e-6&&outputPeak>1e-4);
        if(n==8193&&mode==0) check("latency-only warming retains a real long-IR mismatch",early>1e-4);
        auto* o=new juce::DynamicObject();o->setProperty("N",int(n));o->setProperty("mode",mode);o->setProperty("history",int64_t(h));o->setProperty("maximumError",peak);o->setProperty("rmsError",rms);o->setProperty("latencyOnlyMismatch",early);o->setProperty("outputPeak",outputPeak);observations.add(juce::var(o));
    }
    MatrixConvolver core;check("unprepared core has no history capability",core.preparedInputHistorySamples()==0);
    const auto maxAsset=asset(48000,131072);check("max core stored-input bound",core.prepare(maxAsset.matrix)&&core.preparedInputHistorySamples()==131583);
    core.release();check("released core has no history capability",core.preparedInputHistorySamples()==0);
    auto* report=new juce::DynamicObject();report->setProperty("count",cases.size());report->setProperty("failed",failed);report->setProperty("cases",juce::var(cases));report->setProperty("observations",juce::var(observations));report->setProperty("claimLimit","Prepared in-process audio dependency producer, fixed tolerance with aligned phase and stable controls; not transport handoff, automation state, endpoint or hardware qualification.");return juce::var(report);
}
}
