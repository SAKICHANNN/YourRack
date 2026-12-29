#include "audio/MatrixIrProcessor.h"
#include "audio/PluginLibrary.h"
#include "transport/WorkerProcess.h"
#include "transport/WorkerControlClient.h"
#include "transport/LiveSessionReceipt.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <thread>

namespace aura {
namespace {
using Stereo=std::array<std::vector<float>,2>;
IrAsset asset(uint32_t rate,size_t n=513){IrAsset a;a.sourceRate=rate;a.metadata={"original matrix fixture","source does not exist.wav","synthetic test data"};for(auto& h:a.matrix)h.resize(n);
    a.matrix[0][0]=.7f;a.matrix[0][n-1]=.03f;a.matrix[1][7]=.13f;a.matrix[1][n/2]=-.02f;a.matrix[2][3]=-.11f;a.matrix[2][n-2]=.04f;a.matrix[3][1]=.55f;a.matrix[3][n/2]=.025f;return a;}
Stereo direct(const Stereo& x,const MatrixConvolver::Matrix& h){Stereo y;for(auto& c:y)c.resize(x[0].size());for(size_t j=256;j<x[0].size();++j){double l=0,r=0;const size_t t=j-256;for(size_t k=0;k<h[0].size()&&k<=t;++k){l+=double(h[0][k])*x[0][t-k]+double(h[1][k])*x[1][t-k];r+=double(h[2][k])*x[0][t-k]+double(h[3][k])*x[1][t-k];}y[0][j]=float(l);y[1][j]=float(r);}return y;}
bool await(auto predicate,DWORD limit=3000){const auto end=GetTickCount64()+limit;do{if(predicate())return true;Sleep(1);}while(GetTickCount64()<end);return false;}
struct ExactHandle { HANDLE value=nullptr; ~ExactHandle(){if(value)CloseHandle(value);} };
// The mapping and input/oracle outlive this thread. Destruction always joins,
// including failed save/packet paths, before the owner can stop/unmap its child.
class IrLivePump
{
public:
    IrLivePump(transport::Shared* shared,const Stereo& input,const Stereo& reference)
        : channel(shared),in(input),expected(reference),thread([this]
    {
        const uint32_t sizes[]={1,7,17,32,256,31}; size_t block=0;
        while(!stop.load()&&at<in[0].size())
        {
            if(at>=1024&&!resume.load()){Sleep(1);continue;}
            transport::Packet packet{},out{}; packet.sequence=++sequence;
            packet.count=uint32_t(std::min(size_t(sizes[block++%6]),in[0].size()-at));
            const bool afterAck=resume.load();
            for(uint32_t j=0;j<packet.count;++j)for(size_t c=0;c<2;++c)packet.audio[c][j]=in[c][at+j];
            valid=transport::push(channel->input,packet)&&await([&]{return transport::renderAt(channel->output,sequence,out,dropped);});
            valid=valid&&out.sequence==sequence&&out.count==packet.count&&out.flags==0;
            if(!valid)break;
            for(uint32_t j=0;j<out.count;++j)for(size_t c=0;c<2;++c)
            {
                const double value=out.audio[c][j],delta=value-expected[c][at+j];finite&=std::isfinite(value);
                peak=std::max(peak,std::abs(delta));square+=delta*delta;++samples;
            }
            if(afterAck)postAckFrames+=out.count;
            at+=out.count;progress.store(at);
        }
        done.store(true);
    }){}
    ~IrLivePump(){join();}
    void join(){stop=true;if(thread.joinable())thread.join();}
    std::atomic<bool> resume{false},done{false};std::atomic<size_t> progress{64};
    bool valid=true,finite=true;size_t at=64,samples=0,postAckFrames=0;uint64_t sequence=1,dropped=0;double peak=0,square=0;
private:
    transport::Shared* channel;const Stereo& in;const Stereo& expected;std::atomic<bool> stop{false};std::thread thread;
};
}
juce::var runMatrixIrWorkerTests(const juce::File& executable,const juce::File& directory){
    juce::Array<juce::var> cases,observations;int failed=0;bool allRecovered=true;double worst=0,worstRms=0;
    auto check=[&](const juce::String& name,bool passed){auto* r=new juce::DynamicObject();r->setProperty("name",name);r->setProperty("passed",passed);cases.add(juce::var(r));failed+=!passed;};
    PluginLibrary library;const uint32_t rates[]={44100,48000,96000};const uint32_t pdc[3][3]={{256,403,550},{392,256,526},{392,391,256}};
    auto makeDocument=[&](const IrAsset& original){ProcessGraph graph;graph.protection=false;graph.rate=original.sourceRate==44100?96000:44100;auto slot=library.builtin("matrix-ir");auto* p=dynamic_cast<MatrixIrProcessor*>(slot->processor.get());std::string error;
        check("configured original provider exists",p&&p->setOriginalAsset(original,error));graph.lanes[0]->slots.push_back(std::move(slot));juce::String captureError;auto doc=graph.session(&captureError);check("fresh original session capture",!doc.isVoid()&&captureError.isEmpty());return doc;};
    auto run=[&](const juce::File& source,const juce::File& saved,uint32_t engineRate,uint32_t latency,const Stereo& input,const Stereo& reference,const juce::String& name,const juce::String& originalAIR){
        const auto sourceText=source.loadFileAsString();transport::WorkerProcess worker;
        const bool launched=worker.launch(executable.getFullPathName().toWideCharPointer(),source.getFullPathName().toWideCharPointer(),transport::WorkerProcess::Kind::graph,10000,saved.getFullPathName().toWideCharPointer(),engineRate);
        check(name+" owned process launches",launched);
        const bool ready=launched&&await([&]{const auto phase=worker.poll().phase;return phase==transport::WorkerProcess::Phase::ready||phase==transport::WorkerProcess::Phase::failed;},12000)&&worker.snapshot().phase==transport::WorkerProcess::Phase::ready;
        const bool rateOk=ready&&worker.channel()&&worker.channel()->sampleRate==engineRate&&worker.channel()->preparedSampleRate==engineRate&&worker.snapshot().sampleRate==engineRate&&worker.snapshot().latencyFrames==latency;
        check(name+" declared prepared and actual rate/PDC",rateOk);
        bool processed=ready,finite=true;size_t at=0,block=0;uint64_t sequence=0,dropped=0;double peak=0,square=0;size_t samples=0;const uint32_t counts[]={1,7,17,32,256,31};
        while(processed&&at<input[0].size()){
            const uint32_t count=uint32_t(std::min(size_t(counts[block++%6]),input[0].size()-at));transport::Packet packet{},output{};packet.sequence=++sequence;packet.count=count;
            for(uint32_t j=0;j<count;++j){packet.audio[0][j]=input[0][at+j];packet.audio[1][j]=input[1][at+j];}
            processed=transport::push(worker.channel()->input,packet)&&await([&]{return transport::renderAt(worker.channel()->output,sequence,output,dropped);});
            processed=processed&&output.sequence==sequence&&output.count==count&&output.flags==0;
            for(uint32_t j=0;processed&&j<count;++j)for(size_t c=0;c<2;++c){const double value=output.audio[c][j],delta=value-reference[c][at+j];finite&=std::isfinite(value);peak=std::max(peak,std::abs(delta));square+=delta*delta;++samples;}
            at+=count;
        }
        const double rms=samples?std::sqrt(square/samples):1;worst=std::max(worst,peak);worstRms=std::max(worstRms,rms);
        check(name+" full finite PCM and packet continuity",processed&&at==input[0].size()&&samples==2*input[0].size()&&finite&&!dropped&&peak<=1e-5&&rms<=1e-6);
        const DWORD pid=worker.snapshot().processId;const bool recovered=worker.stop(2000);allRecovered&=recovered&&worker.snapshot().cleanupComplete;
        check(name+" normal exit0 exact owned cleanup",recovered&&worker.snapshot().cleanupComplete&&!worker.snapshot().forced&&worker.snapshot().exitCodeValid&&worker.snapshot().exitCode==0);
        const auto snapshot=juce::JSON::parse(saved);check(name+" stopped snapshot original AIR and actual rate",snapshot.isObject()&&int(snapshot["audio"]["rate"])==int(engineRate)&&snapshot["lanes"][0]["slots"][0]["state"].toString()==originalAIR);
        check(name+" source document remains exact",source.loadFileAsString()==sourceText);
        auto* o=new juce::DynamicObject();o->setProperty("case",name);o->setProperty("pid",int(pid));o->setProperty("frames",int(at));o->setProperty("packets",int(sequence));o->setProperty("engineRate",int(engineRate));o->setProperty("reportedPDC",int(worker.snapshot().latencyFrames));o->setProperty("maximumError",peak);o->setProperty("rmsError",rms);o->setProperty("dropped",int64_t(dropped));o->setProperty("cleanupComplete",worker.snapshot().cleanupComplete);observations.add(juce::var(o));
        return rateOk&&processed&&at==input[0].size()&&samples==2*input[0].size()&&finite&&!dropped&&peak<=1e-5&&rms<=1e-6
            &&recovered&&worker.snapshot().cleanupComplete&&!worker.snapshot().forced&&worker.snapshot().exitCodeValid&&worker.snapshot().exitCode==0
            &&snapshot.isObject()&&int(snapshot["audio"]["rate"])==int(engineRate)&&snapshot["lanes"][0]["slots"][0]["state"].toString()==originalAIR&&source.loadFileAsString()==sourceText;
    };
    for(size_t si=0;si<3;++si)for(size_t di=0;di<3;++di){
        const auto original=asset(rates[si]);auto document=makeDocument(original);if(!document.isObject()||!document["audio"].isObject())continue;document["audio"].getDynamicObject()->setProperty("rate",int(rates[di]==44100?96000:44100));
        const auto air=document["lanes"][0]["slots"][0]["state"].toString();IrResampler::Result converted;std::string error;
        const bool convertedOk=IrResampler::convert(original.matrix,original.sourceRate,rates[di],converted,error);check("qualified original SRC result",convertedOk);if(!convertedOk)continue;
        Stereo input;const size_t total=83+256+converted.matrix[0].size()-1;for(auto& c:input)c.resize(total);
        for(size_t j=0;j<83;++j){input[0][j]=float(.05*std::sin(.27*j));input[1][j]=float(.035*std::cos(.41*j));}input[0][0]+=.1f;input[1][11]-=.07f;
        const auto reference=direct(input,converted.matrix);const auto name=juce::String(rates[si])+"-"+juce::String(rates[di]);
        const auto source=directory.getChildFile("matrix-"+name+".aura"),saved=directory.getChildFile("matrix-"+name+"-stopped.aura"),fresh=directory.getChildFile("matrix-"+name+"-fresh-stopped.aura");
        check(name+" owned source session writes",source.replaceWithText(juce::JSON::toString(document)));
        const bool first=run(source,saved,rates[di],pdc[si][di],input,reference,"initial "+name,air);
        if(first)run(saved,fresh,rates[di],pdc[si][di],input,reference,"fresh snapshot "+name,air);else check(name+" first worker eligible for fresh snapshot replay",false);
    }
    for (const auto pair : std::array<std::array<uint32_t, 2>, 3>{{{48000,192000}, {192000,44100}, {88200,176400}}})
    {
        const auto original=asset(pair[0]); auto document=makeDocument(original);
        if (!document.isObject()) continue;
        const auto air=document["lanes"][0]["slots"][0]["state"].toString();
        IrResampler::Result converted; std::string error;
        const bool convertedOk=IrResampler::convert(original.matrix,pair[0],pair[1],converted,error);
        check("high-rate worker source conversion prepares",convertedOk); if (!convertedOk) continue;
        // SRC is qualified independently; this oracle checks worker convolution,
        // source state preservation and actual selected-rate PDC, never DAC.
        const uint32_t latency=256+converted.additionalLatencySamples;
        Stereo input; const size_t total=83+256+converted.matrix[0].size()-1;
        for (auto& c:input)c.resize(total);
        for(size_t j=0;j<83;++j){input[0][j]=float(.05*std::sin(.27*j));input[1][j]=float(.035*std::cos(.41*j));}
        input[0][0]+=.1f; input[1][11]-=.07f;
        const auto reference=direct(input,converted.matrix);
        const auto name=juce::String(pair[0])+"-"+juce::String(pair[1]);
        const auto source=directory.getChildFile("matrix-high-"+name+".aura"),saved=directory.getChildFile("matrix-high-"+name+"-saved.aura"),fresh=directory.getChildFile("matrix-high-"+name+"-fresh.aura");
        check(name+" high-rate original session writes",source.replaceWithText(juce::JSON::toString(document)));
        if(run(source,saved,pair[1],latency,input,reference,"high initial "+name,air))
            run(saved,fresh,pair[1],latency,input,reference,"high fresh "+name,air);
        else check(name+" high-rate first run permits fresh replay",false);
    }
    for(int variant=0;variant<3;++variant){auto document=makeDocument(asset(variant==2?44100:48000,variant==2?131072:513));if(!document.isObject())continue;auto node=document["lanes"][0]["slots"][0];
        if(variant<2){juce::MemoryBlock bytes;bytes.fromBase64Encoding(node["state"].toString());if(variant==0)static_cast<uint8_t*>(bytes.getData())[16]^=1;else bytes.reset();node.getDynamicObject()->setProperty("state",bytes.toBase64Encoding());}
        const auto source=directory.getChildFile("matrix-negative-"+juce::String(variant)+".aura"),saved=directory.getChildFile("matrix-negative-"+juce::String(variant)+"-snapshot.aura");
        check("negative source writes",source.replaceWithText(juce::JSON::toString(document)));transport::WorkerProcess worker;
        const bool launched=worker.launch(executable.getFullPathName().toWideCharPointer(),source.getFullPathName().toWideCharPointer(),transport::WorkerProcess::Kind::graph,10000,saved.getFullPathName().toWideCharPointer(),variant==2?96000:48000);
        bool sawReady=false;const bool terminal=launched&&await([&]{const auto phase=worker.poll().phase;sawReady|=phase==transport::WorkerProcess::Phase::ready;return phase==transport::WorkerProcess::Phase::failed;},12000);
        const bool noAck=worker.channel()&&worker.channel()->preparedSampleRate==0&&transport::acquire(worker.channel()->ready)!=1;
        check("negative initialisation never prepared or ready "+juce::String(variant),terminal&&!sawReady&&noAck&&!worker.snapshot().initializationError.empty());
        const auto diagnostic=worker.snapshot().initializationError;const bool recovered=worker.stop(2000);allRecovered&=recovered&&worker.snapshot().cleanupComplete;
        check("negative exit3 cleanup no successful snapshot "+juce::String(variant),recovered&&worker.snapshot().cleanupComplete&&!worker.snapshot().forced&&worker.snapshot().exitCodeValid&&worker.snapshot().exitCode==3&&(!saved.existsAsFile()||saved.getSize()==0));
        auto* o=new juce::DynamicObject();o->setProperty("case","negative "+juce::String(variant));o->setProperty("initializationError",juce::String(diagnostic));o->setProperty("exitCode",int(worker.snapshot().exitCode));o->setProperty("cleanupComplete",worker.snapshot().cleanupComplete);observations.add(juce::var(o));
    }
    {
        const auto original=asset(44100);auto document=makeDocument(original);
        const auto liveDirectory=directory.getChildFile("matrix-live");check("live owned directory creates",liveDirectory.createDirectory().wasOk());
        const auto source=liveDirectory.getChildFile("original.aura"),stopped=liveDirectory.getChildFile("stopped.aura");
        const auto text=juce::JSON::toString(document),air=document["lanes"][0]["slots"][0]["state"].toString();
        check("live source original document writes",document.isObject()&&source.replaceWithText(text));
        IrResampler::Result converted;std::string diagnostic;
        const bool convertedOk=IrResampler::convert(original.matrix,44100,48000,converted,diagnostic);check("live qualified SRC wiring",convertedOk);
        if(convertedOk&&document.isObject())
        {
            Stereo input;const size_t total=2048+256+converted.matrix[0].size()-1;for(auto& c:input)c.resize(total);
            for(size_t j=0;j<2048;++j){input[0][j]=float(.05*std::sin(.027*j+.000013*j*j));input[1][j]=float(.035*std::cos(.041*j+.000017*j*j));}
            input[0][0]+=.1f;input[1][11]-=.07f;const auto reference=direct(input,converted.matrix);
            transport::WorkerProcess worker;WorkerControlClient client;ExactHandle exact;
            bool ready=worker.launch(executable.getFullPathName().toWideCharPointer(),source.getFullPathName().toWideCharPointer(),transport::WorkerProcess::Kind::graph,10000,stopped.getFullPathName().toWideCharPointer(),48000)
                &&await([&]{return worker.poll().phase!=transport::WorkerProcess::Phase::starting;},12000)&&worker.snapshot().phase==transport::WorkerProcess::Phase::ready;
            if(ready)exact.value=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,worker.snapshot().processId);
            bool member=false;
            ready=ready&&exact.value&&!worker.queryJobMembership(exact.value,member)&&member
                &&client.attachVerified(worker.mappingName()+L"-Control",GetCurrentProcessId(),worker.snapshot().processId,exact.value)
                &&await([&]{client.poll();return client.current();});
            check("live worker exact HANDLE job and control identity",ready);
            const bool rateOk=ready&&worker.channel()->sampleRate==48000&&worker.channel()->preparedSampleRate==48000&&worker.snapshot().sampleRate==48000&&worker.snapshot().latencyFrames==403;
            check("live worker declared prepared actual rate and PDC",rateOk);
            juce::File captured;bool capturedOk=false,pcm=false,noPcmPending=false,continued=false;double peak=0,rms=1;size_t afterAck=0,framesSeen=0;uint64_t packetCount=0;
            if(ready)
            {
                transport::Packet prefix{},out{};prefix.sequence=1;prefix.count=64;uint64_t dropped=0;
                for(size_t c=0;c<2;++c)for(uint32_t j=0;j<64;++j)prefix.audio[c][j]=input[c][j];
                bool prior=transport::push(worker.channel()->input,prefix)&&await([&]{return transport::renderAt(worker.channel()->output,1,out,dropped);})&&out.sequence==1&&out.count==64&&out.flags==0&&!dropped;
                double prefixSquare=0;
                for(size_t c=0;prior&&c<2;++c)for(uint32_t j=0;j<64;++j){const double value=out.audio[c][j],delta=value-reference[c][j];prior&=std::isfinite(value);peak=std::max(peak,std::abs(delta));prefixSquare+=delta*delta;}
                check("real audio prefix output precedes live request",prior);
                const bool queued=prior&&client.requestSave();const auto intent=client.saveResult();captured=liveSessionFile(liveDirectory,intent.sequence);
                const bool reserved=queued&&await([&]{client.poll();return captured.existsAsFile();});
                Sleep(100);client.poll();
                noPcmPending=reserved&&client.savePending()&&intent.sequence&&intent.workerPid==worker.snapshot().processId&&intent.workerCreated;
                check("old output cannot complete new live ticket during no-PCM pause",noPcmPending);
                IrLivePump pump(worker.channel(),input,reference);
                const bool acknowledged=await([&]{client.poll();return !client.savePending();},5000);
                capturedOk=acknowledged&&client.saveResult().phase==WorkerControlClient::SavePhase::succeeded
                    &&client.saveResult().sequence==intent.sequence&&client.saveResult().workerPid==intent.workerPid&&client.saveResult().workerCreated==intent.workerCreated
                    &&readLiveSessionReceipt(captured,intent.sequence,intent.workerPid,intent.workerCreated);
                check("live ack contains actual closed matching ticket PID creation",capturedOk);
                pump.resume=true;const bool finished=await([&]{client.poll();return pump.done.load();},5000);pump.join();
                peak=std::max(peak,pump.peak);rms=std::sqrt((prefixSquare+pump.square)/double(pump.samples+128));afterAck=pump.postAckFrames;framesSeen=pump.at;packetCount=pump.sequence;
                pcm=prior&&finished&&pump.valid&&pump.finite&&pump.at==total&&pump.samples+128==2*total&&!pump.dropped&&peak<=1e-5&&rms<=1e-6;
                check("live capture preserves full continuous finite IR history PCM",pcm);
                continued=capturedOk&&afterAck>=256;check("real PCM continues after matching save ack",continued);
                const auto live=juce::JSON::parse(captured);
                capturedOk=capturedOk&&live.isObject()&&int(live["audio"]["rate"])==48000&&live["lanes"][0]["slots"][0]["state"].toString()==air;
                check("live file embeds original AIR at actual engine rate",capturedOk);
                worst=std::max(worst,peak);worstRms=std::max(worstRms,rms);
            }
            const DWORD pid=worker.snapshot().processId;const bool recovered=worker.stop(2000);allRecovered&=recovered&&worker.snapshot().cleanupComplete;
            const bool normal=recovered&&worker.snapshot().cleanupComplete&&!worker.snapshot().forced&&worker.snapshot().exitCodeValid&&worker.snapshot().exitCode==0&&exact.value&&WaitForSingleObject(exact.value,0)==WAIT_OBJECT_0;
            check("live owned worker stops normally after audio thread joins",normal);client.close();
            const auto saved=juce::JSON::parse(stopped);
            const bool stoppedOk=saved.isObject()&&int(saved["audio"]["rate"])==48000&&saved["lanes"][0]["slots"][0]["state"].toString()==air;
            check("live stop snapshot original AIR and actual rate",stoppedOk);
            const bool sourceExact=source.loadFileAsString()==text;check("live request never overwrites original input",sourceExact);
            auto* observation=new juce::DynamicObject();observation->setProperty("case","live 44100-48000");observation->setProperty("pid",int(pid));observation->setProperty("frames",int(framesSeen));observation->setProperty("packets",int64_t(packetCount));observation->setProperty("framesAfterAck",int(afterAck));observation->setProperty("maximumError",peak);observation->setProperty("rmsError",rms);observation->setProperty("cleanupComplete",worker.snapshot().cleanupComplete);observations.add(juce::var(observation));
            IrResampler::Result freshConverted;const bool freshOk=IrResampler::convert(original.matrix,44100,96000,freshConverted,diagnostic);
            const bool eligible=rateOk&&noPcmPending&&continued&&capturedOk&&pcm&&normal&&stoppedOk&&sourceExact&&freshOk;
            check("fresh live-replay source eligible",eligible);
            if(eligible)
            {
                Stereo freshInput;const size_t freshTotal=2048+256+freshConverted.matrix[0].size()-1;for(auto& c:freshInput)c.resize(freshTotal);
                for(size_t c=0;c<2;++c)std::copy_n(input[c].begin(),2048,freshInput[c].begin());
                run(captured,liveDirectory.getChildFile("fresh-96000-stopped.aura"),96000,550,freshInput,direct(freshInput,freshConverted.matrix),"fresh live 44100-96000",air);
            }
        }
    }
    auto* report=new juce::DynamicObject();report->setProperty("count",cases.size());report->setProperty("failed",failed);report->setProperty("cases",juce::var(cases));report->setProperty("observations",juce::var(observations));report->setProperty("allRecovered",allRecovered);report->setProperty("maximumError",worst);report->setProperty("rmsError",worstRms);report->setProperty("claimLimit","Actual owned synthetic DSP worker PCM/PDC/stopped and ticket-fenced live snapshots; qualified SRC wiring only, no UI, endpoint, hardware or long-IR handoff qualification.");return juce::var(report);
}
}
