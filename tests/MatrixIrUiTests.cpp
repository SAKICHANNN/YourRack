#include "ui/RackView.h"
#include "audio/MatrixIrProcessor.h"
#include "audio/FactoryPresets.h"
#include "ui/RoomSceneDesigner.h"
#include "ui/MatrixIrEditor.h"
#include <bit>
#include <cmath>
#include <limits>

namespace aura
{
juce::var runMatrixIrHeadroomEditorTests(const juce::File& directory)
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool ok)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", "IR headroom editor: " + name);
        item->setProperty("passed", ok); cases.add(juce::var(item)); failed += !ok;
    };
    const auto result = [&]
    {
        auto* report = new juce::DynamicObject(); report->setProperty("count", cases.size());
        report->setProperty("failed", failed); report->setProperty("cases", juce::var(cases));
        report->setProperty("audioStreamsStarted", false); return juce::var(report);
    };
    IrAsset asset; asset.sourceRate = 48000; asset.metadata = {"Headroom fixture", "synthetic four-path response", "test data"};
    asset.matrix = {{{2.f, .5f}, {-.75f, .25f}, {-.125f, .125f}, {.5f, -.5f}}};
    auto owner = std::make_unique<MatrixIrProcessor>(); auto& effect = *owner; std::string error;
    check("response configures", effect.setOriginalAsset(asset, error)); effect.prepareToPlay(48000, 256);
    check("actual four-path bound is prepared", effect.isPrepared() && effect.preparedMaximumGainBound() == 3.5);
    auto editor = std::unique_ptr<juce::AudioProcessorEditor>(effect.createEditor());
    const auto find = [&](const juce::String& id) -> juce::Component*
    {
        std::function<juce::Component*(juce::Component&)> visit = [&](juce::Component& c) -> juce::Component*
        {
            if (c.getComponentID() == id) return &c;
            for (auto* child : c.getChildren()) if (auto* match = visit(*child)) return match;
            return nullptr;
        };
        return visit(*editor);
    };
    auto* trim = dynamic_cast<juce::Slider*>(find("matrixIrTrim"));
    auto* mix = dynamic_cast<juce::Slider*>(find("matrixIrMix"));
    auto* button = dynamic_cast<juce::TextButton*>(find("matrixIrHeadroom"));
    auto* dry = dynamic_cast<juce::TextButton*>(find("matrixIrDry"));
    auto* response = dynamic_cast<juce::TextButton*>(find("virtualSpeakerResponse"));
    check("same real machine has trim, mix and coefficient action", trim && mix && button && dry && response);
    if (!trim || !mix || !button || !dry || !response) return result();
    mix->setValue(37, juce::sendNotificationSync);
    const auto pdc = effect.getLatencySamples(); const auto tail = effect.getTailLengthSeconds();
    button->onClick();
    check("button uses real attachment and downward .01dB trim", std::abs(effect.outputTrimDb() + 11.89f) < 1e-5
        && effect.wetMixPercent() == 37 && effect.getLatencySamples() == pdc && effect.getTailLengthSeconds() == tail);
    check("chosen trim satisfies 1dB coefficient bound", std::pow(10., effect.outputTrimDb() / 20.) * 3.5 <= std::pow(10., -1. / 20.));
    check("original coefficients and provenance are untouched", effect.originalAsset().matrix == asset.matrix
        && effect.originalAsset().metadata.provenance == asset.metadata.provenance);
    trim->setValue(-20, juce::sendNotificationSync); button->onClick();
    check("headroom never raises an existing lower setting", effect.outputTrimDb() == -20);
    trim->setValue(-12, juce::sendNotificationSync);
    const auto time = juce::Time::getCurrentTime();
    const auto down = juce::Point<float>(float(trim->getWidth()) * .4f, 12);
    const auto event = [&](juce::Point<float> point, bool dragged, int clicks = 1)
    { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
        juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
        trim, trim, time, down, time, clicks, dragged); };
    trim->mouseDown(event(down, false)); const auto beforeDrag = effect.outputTrimDb();
    trim->mouseDrag(event(down.translated(25, 0), true));
    check("native fader drag publishes before release", effect.outputTrimDb() > beforeDrag
        && effect.outputTrimDb() == float(trim->getValue()));
    trim->mouseUp(event(down.translated(25, 0), true)); trim->mouseDoubleClick(event(down, false, 2));
    check("actual double click restores zero", trim->isDoubleClickReturnEnabled() && trim->getDoubleClickReturnValue() == 0 && effect.outputTrimDb() == 0);
    trim->setValue(-3, juce::sendNotificationSync);
    check("dB value entry refuses invalid and out-of-range text", trim->getValueFromText("-6.25 dB") == -6.25
        && trim->getValueFromText("nan") == -3 && trim->getValueFromText("13 dB") == -3);
    dry->onClick(); trim->setValue(-9, juce::sendNotificationSync); dry->onClick();
    check("trim leaves temporary dry comparison recall intact", effect.wetMixPercent() == 37 && effect.outputTrimDb() == -9);
    button->onClick();
    const auto render = [&](const juce::String& name)
    {
        const auto file = directory.getChildFile(name); if (!directory.createDirectory().wasOk() || file.exists()) return false;
        auto stream = file.createOutputStream(); return stream && juce::PNGImageFormat().writeImageToStream(editor->createComponentSnapshot(editor->getLocalBounds(), true, 1.5f), *stream);
    };
    check("headroom controls fit hardware face and retain scale", editor->getLocalBounds().contains(trim->getBounds())
        && editor->getLocalBounds().contains(button->getBounds()) && !trim->getBounds().intersects(button->getBounds())
        && bool(trim->getProperties()["auraGainFader"]) && render("machine.png"));
    response->onClick();
    check("response view retains reachable same controls", editor->getLocalBounds().contains(trim->getBounds())
        && editor->getLocalBounds().contains(button->getBounds()) && trim->isVisible() && button->isVisible() && render("response.png"));
    effect.releaseResources(); const auto stoppedTrim = effect.outputTrimDb(); button->onClick();
    check("dispatch rechecks unprepared lifetime and preserves trim", !button->isEnabled()
        && !std::isfinite(effect.preparedMaximumGainBound()) && effect.outputTrimDb() == stoppedTrim);
    editor.reset();
    for (auto& path : asset.matrix) path = {100.f};
    check("large response remains a valid authored asset", effect.setOriginalAsset(asset, error)); effect.prepareToPlay(48000, 256);
    editor.reset(effect.createEditor()); trim = dynamic_cast<juce::Slider*>(find("matrixIrTrim"));
    button = dynamic_cast<juce::TextButton*>(find("matrixIrHeadroom"));
    if (trim && button) { trim->setValue(-7, juce::sendNotificationSync); button->onClick(); }
    check("insufficient trim range refuses without clamp or boost", trim && button && effect.outputTrimDb() == -7 && render("insufficient.png"));
    editor.reset();
    {
        RackView rack(true, false);
        for (auto& path : asset.matrix) path = {.25f, -.125f};
        const bool inserted = rack.adoptIrAsset(0, -1, rack.graphRevision, asset);
        auto* original = inserted ? dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get()) : nullptr;
        if (original) { original->setParameterPlain("mix", 37); original->setParameterPlain("trim", -13.25f); }
        check("ordinary authoring inserts same processor", original != nullptr);
        if (original)
        {
            rack.engine.lanes[0]->slots[0]->nodeGainDb = -3.5f;
            rack.editSlot(0, 0);
            check("stopped real editor prepares only its owned response before playback", original->isPrepared()
                && original->preparedSampleRate() == 48000 && std::isfinite(original->preparedMaximumGainBound()) && !rack.engine.running);
            rack.closeEditors();
            asset.matrix[0][0] = .5f;
            const bool changed = rack.adoptIrAsset(0, 0, rack.graphRevision, asset);
            auto* replaced = changed ? dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get()) : nullptr;
            check("response replacement retains fixed trim, mix and node gain", replaced && replaced->outputTrimDb() == -13.25f
                && replaced->wetMixPercent() == 37 && rack.engine.lanes[0]->slots[0]->nodeGainDb.load() == -3.5f);
            juce::String detail; const auto document = rack.engine.session(&detail);
            ProcessGraph restored; const auto loaded = detail.isEmpty() && restored.loadSession(document, rack.library).isEmpty();
            auto* reopened = loaded ? dynamic_cast<MatrixIrProcessor*>(restored.lanes[0]->slots[0]->processor.get()) : nullptr;
            check("normal saved scene reopens real MIR2 trim without rewriting asset", reopened && reopened->outputTrimDb() == -13.25f
                && reopened->wetMixPercent() == 37 && reopened->originalAsset().matrix == asset.matrix);
        }
    }
    return result();
}
namespace
{
juce::MemoryBlock wav(const std::vector<int>& paths, int frames=16)
{
    juce::MemoryOutputStream out;
    out.write("RIFF",4); out.writeInt(36+int(paths.size())*frames*4); out.write("WAVEfmt ",8);
    out.writeInt(16); out.writeShort(3); out.writeShort(short(paths.size()));
    out.writeInt(44100); out.writeInt(44100*int(paths.size())*4);
    out.writeShort(short(paths.size()*4)); out.writeShort(32); out.write("data",4); out.writeInt(int(paths.size())*frames*4);
    for(int n=0;n<frames;++n) for(int path:paths)
        out.writeInt(std::bit_cast<int32_t>(float((path+1)*.01*(n+1))));
    return out.getMemoryBlock();
}
}
juce::var RackView::matrixIrUiTests()
{
    RackView rack(true); juce::Array<juce::var> cases; int failed=0;
    auto check=[&](const juce::String& name,bool passed) { auto* c=new juce::DynamicObject(); c->setProperty("name","matrix-ir UI: "+name); c->setProperty("passed",passed); cases.add(juce::var(c)); failed+=!passed; };
    const auto directory=juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("aura-ir-ui-"+juce::Uuid().toString());
    check("owned fixture directory",directory.createDirectory().wasOk());
    const auto four=directory.getChildFile("four.wav"),left=directory.getChildFile("left-source.wav"),right=directory.getChildFile("right-source.wav"),bad=directory.getChildFile("damaged.wav");
    auto write=[&](const juce::File& file,const std::vector<int>& paths) { auto bytes=wav(paths); return file.replaceWithData(bytes.getData(),bytes.getSize()); };
    check("four/pair independent IEEE WAV fixtures write",write(four,{0,1,2,3})&&write(left,{0,2})&&write(right,{1,3})&&bad.replaceWithText("bad RIFF"));
    auto state=[&] { juce::String error; const auto result=rack.engine.session(&error); check("fresh authored capture",result.isObject()&&error.isEmpty()); return result; };
    auto exact=[&](const juce::var& document) { return juce::JSON::toString(state())==juce::JSON::toString(document); };
    check("four channel import inserts configured provider",rack.adoptIrFiles(0,-1,rack.graphRevision,four,{},false)&&rack.engine.lanes[0]->slots.size()==1);
    auto* processor=dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get());
    bool original=processor&&processor->originalAsset().sourceRate==44100;
    for(int path=0;processor&&path<4;++path) for(int n=0;n<16;++n) original&=processor->originalAsset().matrix[size_t(path)][size_t(n)]==float((path+1)*.01*(n+1));
    check("four mapping preserves original float values",original);
    auto prior=state();
    check("bad file leaves exact slot and original state",!rack.adoptIrFiles(0,0,rack.graphRevision,bad,{},false)&&exact(prior));
    check("cancelled file leaves exact session",!rack.adoptIrFiles(0,0,rack.graphRevision,{}, {},false)&&exact(prior));
    check("stale revision cannot replace current node",!rack.adoptIrFiles(0,0,rack.graphRevision+1,four,{},false)&&exact(prior));
    rack.requestedRate=192000;
    check("192k stopped import prepares ordinary original IR",rack.adoptIrFiles(0,0,rack.graphRevision,four,{},false));
    prior=state();
    juce::String highRateSummary;
    check("192k IR editor reports requested processing rate and PDC",rack.irDetails(0,0,&highRateSummary).contains("192000 Hz") && highRateSummary.contains("192000 Hz / MACHINE PDC"));
    rack.requestedRate=384000;
    check("384k internal IR import preserves authored asset",rack.adoptIrFiles(0,0,rack.graphRevision,four,{},false)&&exact(prior));
    check("384k IR editor reports actual requested processing rate",rack.irDetails(0,0,&highRateSummary).contains("384000 Hz") && highRateSummary.contains("384000 Hz / MACHINE PDC"));
    rack.requestedRate=384001;
    check("off-nominal engine rate leaves original session",!rack.adoptIrFiles(0,0,rack.graphRevision,four,{},false)&&exact(prior)); rack.requestedRate=48000;
    check("missing second stereo file leaves exact graph",!rack.adoptIrFiles(0,0,rack.graphRevision,left,{},true)&&exact(prior));
    check("declaring stereo file as four channels rejects",!rack.adoptIrFiles(0,0,rack.graphRevision,left,{},false)&&exact(prior));
    const auto tooLarge=directory.getChildFile("over-read-limit.wav"),tooLong=directory.getChildFile("over-src-limit.wav");
    { auto stream=tooLarge.createOutputStream(); check("oversized owned file writes",stream&&stream->setPosition(int64_t(IrAssetCodec::maxBytes))&&stream->writeByte(0)); }
    check("bounded reader refuses oversized file without replacement",!rack.adoptIrFiles(0,0,rack.graphRevision,tooLarge,{},false)&&exact(prior));
    const auto longWav=wav({0,1,2,3},131072); check("maximum source fixture writes",tooLong.replaceWithData(longWav.getData(),longWav.getSize()));
    rack.requestedRate=96000; check("derived SRC overlimit refuses candidate atomically",!rack.adoptIrFiles(0,0,rack.graphRevision,tooLong,{},false)&&rack.notice.contains("IR output size")&&exact(prior)); rack.requestedRate=48000;
    check("IR authoring selects wholechain 4x while retaining base request",rack.engine.setOversamplingFactor(4).isEmpty()
        &&rack.requestedProcessingRate()==192000&&rack.requestedProcessingBlock()==1024);
    prior=state();
    check("IR details distinguish base output from internal processing and machine PDC",
        rack.irDetails(0,0,&highRateSummary).contains("PROCESSING AT 192000 Hz")
        &&rack.irDetails(0,0).contains("Base/output request: 48000 Hz / 4x")
        &&highRateSummary.contains("192000 Hz / MACHINE PDC"));
    const auto highRateLong=directory.getChildFile("fits-base-not-internal.wav");
    const auto highRateLongBytes=wav({0,1,2,3},40000);
    check("base-only fitting response fixture writes",highRateLong.replaceWithData(highRateLongBytes.getData(),highRateLongBytes.getSize()));
    check("4x IR import rejects complete internal response length before replacing original",
        !rack.adoptIrFiles(0,0,rack.graphRevision,highRateLong,{},false)&&rack.notice.contains("IR output size")&&exact(prior));
    const auto highRateTarget=rack.engine.lanes[0]->slots[0]->instanceId;
    check("4x configured machine replacement rejects same oversized IR and preserves graph",
        !rack.adoptIrFiles(0,0,rack.graphRevision,highRateLong,{},false,false,false,{},highRateTarget)
        &&rack.notice.contains("IR output size")&&exact(prior));
    rack.requestedRate=96000;
    check("96k base 4x valid IR adopts without rewriting original source asset",rack.adoptIrFiles(0,0,rack.graphRevision,four,{},false)&&exact(prior));
    const auto* highRateOriginal=dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get());
    check("4x IR editor retains original source rate and complete authored samples",highRateOriginal
        &&highRateOriginal->originalAsset().sourceRate==44100&&highRateOriginal->originalAsset().matrix[0].size()==16
        &&highRateOriginal->originalAsset().matrix[3][15]==float(4*.01*16));
    check("96k base 4x IR summary uses 384k internal clock",rack.irDetails(0,0,&highRateSummary).contains("Base/output request: 96000 Hz / 4x")
        &&highRateSummary.contains("384000 Hz / MACHINE PDC"));
    rack.requestedBlock=8192;
    check("machine factory capacity caps oversampled block at graph maximum",rack.requestedProcessingBlock()==8192);
    rack.requestedBlock=std::numeric_limits<int>::max();
    check("invalid base block is rejected before oversampling multiplication",rack.requestedProcessingBlock()==0);
    rack.requestedBlock=256;rack.requestedRate=48000;
    check("IR authoring restores exact 1x processing intent",rack.engine.setOversamplingFactor(1).isEmpty()&&rack.engine.getOversamplingFactor()==1);prior=state();
    rack.engine.lanes[0]->slots[0]->bypass=true;
    rack.engine.lanes[0]->slots[0]->nodeGainDb=-12.3f;
    processor=dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get());
    if(processor) processor->setParameterPlain("mix",37);
    const auto retainedNode=rack.engine.lanes[0]->slots[0]->instanceId;
    check("replacement fixture uses an explicit listening path",rack.engine.setRoutingConnections({
        {"INPUT",0,retainedNode,0,0},{"INPUT",1,retainedNode,1,0},
        {retainedNode,0,"OUTPUT",0,0},{retainedNode,1,"OUTPUT",1,0}}).isEmpty());
    const auto retainedRoutes=rack.engine.routingConnections();
    auto record=juce::var(new juce::DynamicObject()); record.getDynamicObject()->setProperty("testExtension","retained"); rack.engine.lanes[0]->slots[0]->sessionRecord=record;
    rack.engine.lanes[0]->slots[0]->identity.getDynamicObject()->setProperty("futureIdentity","identity-extension");
    rack.engine.lanes[0]->slots[0]->locator.getDynamicObject()->setProperty("futureLocator","locator-extension");
    check("ordered stereo pair replaces original node",rack.adoptIrFiles(0,0,rack.graphRevision,left,right,true)&&rack.engine.lanes[0]->slots.size()==1);
    processor=dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get()); original=processor!=nullptr;
    for(int path=0;processor&&path<4;++path) for(int n=0;n<16;++n) original&=processor->originalAsset().matrix[size_t(path)][size_t(n)]==float((path+1)*.01*(n+1));
    check("stereo columns map LL/RL and LR/RR exactly",original);
    auto pairDocument=state();
    check("replacement retains bypass and node extensions",bool(pairDocument["lanes"][0]["slots"][0]["bypass"])&&pairDocument["lanes"][0]["slots"][0]["testExtension"].toString()=="retained");
    check("replacement retains physical node identity routing gain and dry wet mix",rack.engine.lanes[0]->slots[0]->instanceId==retainedNode
        &&rack.engine.routingConnections()==retainedRoutes&&rack.engine.lanes[0]->slots[0]->nodeGainDb.load()==-12.3f
        &&processor&&processor->wetMixPercent()==37);
    check("replacement retains nested identity and locator extensions",pairDocument["lanes"][0]["slots"][0]["identity"]["futureIdentity"].toString()=="identity-extension"&&pairDocument["lanes"][0]["slots"][0]["locator"]["futureLocator"].toString()=="locator-extension");
    const auto details=rack.irDetails(0,0);
    check("details show original and current processing separately",details.contains("Source rate: 44100")&&details.contains("Samples per path: 16")&&details.contains("PDC: 403")&&details.contains("Content SHA-256:")&&details.contains("Not supplied")&&details.contains("Response support:")&&details.contains("left-source.wav")&&details.contains("right-source.wav"));
    auto broken=pairDocument.clone(); broken["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state",juce::MemoryBlock("broken",6).toBase64Encoding());
    check("bad embedded state produces retained missing node",rack.engine.loadSession(broken,rack.library).isEmpty()&&rack.engine.hasMissing()); ++rack.graphRevision;
    const auto missing=state();
    check("bad replacement preserves damaged bytes",!rack.adoptIrFiles(0,0,rack.graphRevision,bad,{},false)&&exact(missing));
    check("missing detail explains explicit repair",rack.irDetails(0,0).contains("Original state remains embedded"));
    check("valid replacement repairs missing provider",rack.adoptIrFiles(0,0,rack.graphRevision,four,{},false)&&!rack.engine.hasMissing());
    check("repair retains node extension and fresh AIR",state()["lanes"][0]["slots"][0]["testExtension"].toString()=="retained"&&state()["lanes"][0]["slots"][0]["state"].toString()!=missing["lanes"][0]["slots"][0]["state"].toString());
    auto future=state(); future["lanes"][0]["slots"][0]["identity"].getDynamicObject()->setProperty("builtinVersion",2);
    check("future identity retained as missing",rack.engine.loadSession(future,rack.library).isEmpty()&&rack.engine.hasMissing()); ++rack.graphRevision;
    check("explicit replacement adopts supported current identity",rack.adoptIrFiles(0,0,rack.graphRevision,four,{},false)&&!rack.engine.hasMissing()&&int(state()["lanes"][0]["slots"][0]["identity"]["builtinVersion"])==1);
    check("repair also retains nested locator extensions",state()["lanes"][0]["slots"][0]["locator"]["futureLocator"].toString()=="locator-extension");
    check("master chain import uses same candidate path",rack.adoptIrFiles(-1,-1,rack.graphRevision,four,{},false)&&rack.engine.master.slots.size()==1);
    for(int n=1;n<8;++n) rack.engine.lanes[0]->slots.push_back(rack.library.builtin("Trim"));
    prior=state(); check("full chain refuses insert atomically",!rack.adoptIrFiles(0,-1,rack.graphRevision,four,{},false)&&exact(prior));
    rack.irImportPending=true; juce::String error;
    prior=state(); check("pending native chooser blocks unrelated adoption",!rack.adoptIrFiles(-1,0,rack.graphRevision,four,{},false)&&exact(prior));
    check("pending native chooser prevents authoring finish",rack.finishAuthoring(error,true).isVoid()&&!error.isEmpty()&&!rack.authoringFinished); rack.irImportPending=false;
    rack.showIrDetails(0,0);
    check("real detail component opens",rack.irDetailsWindow&&rack.irDetailsWindow->isVisible());
    if(rack.irDetailsWindow)
    {
        const auto image=rack.irDetailsWindow->createComponentSnapshot(rack.irDetailsWindow->getLocalBounds(),true,1.5f);
        auto stream=directory.getChildFile("details.png").createOutputStream(); juce::PNGImageFormat png;
        check("detail screenshot artifact writes",stream&&png.writeImageToStream(image,*stream));
    }
    rack.closeEditors();
    {
        RackView spatial(true); juce::String diagnostic;
        const auto document = makeFactoryPreset("nearfield-room", diagnostic);
        check("spatial panel loads actual embedded scene", diagnostic.isEmpty() && spatial.engine.loadSession(document, spatial.library).isEmpty());
        juce::String summary; spatial.irDetails(0, 0, &summary);
        check("spatial panel summary uses actual SRC/PDC calculation", summary.contains("48000 Hz / MACHINE PDC 256") && summary.contains("5.33 ms"));
        spatial.showIrDetails(0, 0);
        auto* content = spatial.irDetailsWindow ? spatial.irDetailsWindow->getContentComponent() : nullptr;
        std::function<juce::Component*(juce::Component*, const juce::String&)> find = [&](juce::Component* c, const juce::String& id) -> juce::Component*
        {
            if (!c) return nullptr; if (c->getComponentID() == id) return c;
            for (auto* child : c->getChildren()) if (auto* hit = find(child, id)) return hit;
            return nullptr;
        };
        auto* range = dynamic_cast<juce::ComboBox*>(find(content, "irTimeRange"));
        check("spatial panel exposes early/full time range and replacement", range && range->isEnabled() && range->getSelectedId() == 1 && find(content, "replaceIr"));
        auto screenshot = [&](const juce::String& name)
        {
            if (!content) return false;
            auto stream = directory.getChildFile(name).createOutputStream(); juce::PNGImageFormat png;
            return stream && png.writeImageToStream(content->createComponentSnapshot(content->getLocalBounds(), true, 1.5f), *stream);
        };
        check("spatial response display renders real asset", screenshot("spatial-room.png"));
        if (range) range->setSelectedId(2, juce::sendNotificationSync);
        check("full response range remains available", range && range->getSelectedId() == 2 && screenshot("spatial-room-full.png"));
        spatial.closeEditors();
        auto* matrix = dynamic_cast<MatrixIrProcessor*>(spatial.engine.lanes[0]->slots[0]->processor.get());
        IrAsset late; late.sourceRate = 48000; late.metadata = {"Gain and late response fixture", "owned synthetic UI fixture", "test data"};
        for (auto& path : late.matrix) path.assign(4800, 0);
        late.matrix[0][10] = 2; late.matrix[2][4000] = -.4f;
        std::string failure;
        check("display fixture retains amplification and negative late coefficient", matrix && matrix->setOriginalAsset(late, failure));
        spatial.showIrDetails(0, 0); content = spatial.irDetailsWindow ? spatial.irDetailsWindow->getContentComponent() : nullptr;
        range = dynamic_cast<juce::ComboBox*>(find(content, "irTimeRange"));
        check("early range amplified coefficient screenshot writes", screenshot("spatial-gain-early.png"));
        if (range) range->setSelectedId(2, juce::sendNotificationSync);
        check("full range late response screenshot writes", screenshot("spatial-gain-full.png"));
        auto damaged = document.clone(); damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state", juce::MemoryBlock("broken",6).toBase64Encoding());
        spatial.closeEditors();
        check("spatial missing scene preserves damaged state", spatial.engine.loadSession(damaged, spatial.library).isEmpty() && spatial.engine.hasMissing());
        spatial.showIrDetails(0, 0); content = spatial.irDetailsWindow ? spatial.irDetailsWindow->getContentComponent() : nullptr;
        range = dynamic_cast<juce::ComboBox*>(find(content, "irTimeRange"));
        check("missing response disables plotted range and offers repair", range && !range->isEnabled() && find(content, "replaceIr") && screenshot("spatial-missing.png"));
        spatial.closeEditors();
    }
    {
        RackView independent(true); independent.requestedRate=44100;
        const auto monoFile=directory.getChildFile("independent-mono.wav"), stereoFile=directory.getChildFile("independent-stereo.wav");
        const auto monoBytes=wav({0}), stereoBytes=wav({0,3});
        check("independent owned WAV fixtures saved",monoFile.replaceWithData(monoBytes.getData(),monoBytes.getSize())
            &&stereoFile.replaceWithData(stereoBytes.getData(),stereoBytes.getSize()));
        juce::String correctionNode;
        std::vector<ProcessGraph::RouteConnection> correctionRoutes;
        for(bool mono:{true,false})
        {
            const auto file=mono?monoFile:stereoFile;
            check(mono?"mono correction adopts both channels":"stereo correction replaces independent left and right",independent.adoptIrFiles(0,mono?-1:0,independent.graphRevision,file,{},false,true));
            if(mono)
            {
                correctionNode=independent.engine.lanes[0]->slots[0]->instanceId;
                correctionRoutes={{"INPUT",0,correctionNode,0,0},{"INPUT",1,correctionNode,1,0},
                    {correctionNode,0,"OUTPUT",0,0},{correctionNode,1,"OUTPUT",1,0}};
                check("independent PCM fixture explicitly connects its new IR",independent.engine.setRoutingConnections(correctionRoutes).isEmpty());
            }
            else check("independent replacement retains the same connected node",independent.engine.lanes[0]->slots[0]->instanceId==correctionNode
                &&independent.engine.routingConnections()==correctionRoutes);
            const auto* correctionProcessor=dynamic_cast<MatrixIrProcessor*>(independent.engine.lanes[0]->slots[0]->processor.get());
            bool mapped=correctionProcessor!=nullptr;
            for(size_t n=0;correctionProcessor&&n<16;++n)
            {
                const auto& matrix=correctionProcessor->originalAsset().matrix;
                mapped&=matrix[0][n]==float(.01*(n+1))&&matrix[3][n]==float((mono?.01:.04)*(n+1))
                    &&std::bit_cast<uint32_t>(matrix[1][n])==0&&std::bit_cast<uint32_t>(matrix[2][n])==0;
            }
            check(mono?"mono duplicates direct response without crossfeed":"stereo response uses only diagonal paths",mapped);
            juce::String diagnostic;const auto document=independent.engine.session(&diagnostic);
            const auto retained=file.getSiblingFile(file.getFileName()+".retained");
            check("owned source WAV retained under another name before restore",file.moveFileTo(retained)&&!file.existsAsFile()&&retained.existsAsFile());
            ProcessGraph restored;restored.protection=false;
            check("independent response embeds existing AIR and reloads without original path",document.isObject()&&diagnostic.isEmpty()
                &&restored.loadSession(document,independent.library).isEmpty()&&!restored.hasMissing());
            restored.protection=false;
            const auto ready=restored.prepare(44100,256).isEmpty();
            check("independent correction retains convolution PDC",ready&&restored.pdcLatency==256);
            double maximum=0;bool finite=true;
            if(ready)for(int block=0;block<4;++block)
            {
                std::array<float,256> inputLeft{},inputRight{},outLeft{},outRight{};
                if(block==0){inputLeft[0]=.5f;inputRight[31]=-.25f;}
                const float* inputChannels[]{inputLeft.data(),inputRight.data()};float* outputChannels[]{outLeft.data(),outRight.data()};
                restored.process(inputChannels,2,outputChannels,2,256);
                for(int n=0;n<256;++n)
                {
                    const int at=block*256+n,l=at-256,r=at-287;
                    const double expectedL=l>=0&&l<16?.5*float(.01*(l+1)):0;
                    const double expectedR=r>=0&&r<16?-.25*float((mono?.01:.04)*(r+1)):0;
                    finite&=std::isfinite(outLeft[size_t(n)])&&std::isfinite(outRight[size_t(n)]);
                    maximum=std::max({maximum,std::abs(outLeft[size_t(n)]-expectedL),std::abs(outRight[size_t(n)]-expectedR)});
                }
            }
            restored.stop();
            check("actual restored graph produces independent channel convolution",ready&&finite&&maximum<2e-6);
        }
        const auto before=juce::JSON::toString(independent.engine.session());const auto revision=independent.graphRevision;
        check("independent mode rejects matrix WAV without replacing existing correction",!independent.adoptIrFiles(0,0,revision,four,{},false,true)
            &&independent.graphRevision==revision&&juce::JSON::toString(independent.engine.session())==before);
        check("contradictory pair and independent mapping rejects atomically",!independent.adoptIrFiles(0,0,revision,left,right,true,true)
            &&independent.graphRevision==revision&&juce::JSON::toString(independent.engine.session())==before);
    }
    {
        RackView large(true); large.requestedRate=44100;
        // Isolated authoring starts with one storage lane. This session-size
        // fixture intentionally needs two lanes for its eleven existing IRs.
        large.engine.addLane();
        IrAsset maximum; std::string diagnostic;
        check("max fixture decoded for prospective consumer test",IrAssetCodec::importMatrixWav({static_cast<const uint8_t*>(longWav.getData()),longWav.getSize()},{"maximum","owned fixture","synthetic"},maximum,diagnostic));
        bool configured=true;
        for(int n=0;n<11;++n)
        {
            auto node=large.library.builtin("matrix-ir"); auto* p=dynamic_cast<MatrixIrProcessor*>(node->processor.get());
            configured&=p&&p->setOriginalAsset(maximum,diagnostic); large.engine.lanes[size_t(n/8)]->slots.push_back(std::move(node));
        }
        check("eleven maximum authored assets configure",configured);
        large.engine.lanes[0]->slots[0]->bypass=true;
        const auto base=large.engine.session(&error); const auto serialized=juce::JSON::toString(base); const auto revision=large.graphRevision;
        check("existing large authored document still saves",base.isObject()&&error.isEmpty());
        check("actual IR consumer rejects unsavable twelfth asset",!large.adoptIrFiles(1,-1,revision,tooLong,{},false)&&large.notice.contains("32 MiB")&&large.graphRevision==revision&&large.engine.lanes[1]->slots.size()==3&&juce::JSON::toString(large.engine.session())==serialized);
        check("short asset still replaces large slot and saves",large.adoptIrFiles(0,0,revision,four,{},false)&&large.engine.session(&error).isObject()&&error.isEmpty()&&large.engine.lanes[0]->slots[0]->bypass);
    }
    {
        RackView room(true); RoomSceneConfig configuration; IrAsset asset; std::string diagnostic;
        check("room designer builds embedded geometric candidate",makeRoomIr(configuration,asset,diagnostic));
        check("room candidate uses stopped normal graph adoption",room.adoptIrAsset(0,-1,room.graphRevision,asset));
        const auto saved=room.engine.session(); const auto serialized=juce::JSON::toString(saved);
        check("stale room edit preserves saved graph",!room.adoptIrAsset(0,0,room.graphRevision+1,asset)&&juce::JSON::toString(room.engine.session())==serialized);
        room.showRoomDesigner(0,0,room.graphRevision);
        auto* panel=room.roomDesigner.get();
        check("room window reserves offline authoring",panel&&room.irImportPending&&room.authoringBusy());
        auto* depth=panel?dynamic_cast<juce::Slider*>(panel->findChildWithID("roomDepth")):nullptr;
        auto* distance=panel?dynamic_cast<juce::Slider*>(panel->findChildWithID("roomDistance")):nullptr;
        auto* apply=panel?dynamic_cast<juce::TextButton*>(panel->findChildWithID("roomApply")):nullptr;
        if(depth) depth->setValue(3,juce::sendNotificationSync);
        if(distance) distance->setValue(4,juce::sendNotificationSync);
        check("seat outside room disables embed without changing graph",apply&&!apply->isEnabled()&&juce::JSON::toString(room.engine.session())==serialized);
        if(depth) depth->setValue(8,juce::sendNotificationSync);
        check("valid geometry recovers native embed control",apply&&apply->isEnabled());
        if(panel)
        {
            auto stream=directory.getChildFile("room-atelier.png").createOutputStream(); juce::PNGImageFormat png;
            check("native room atelier screenshot writes",stream&&png.writeImageToStream(panel->createComponentSnapshot(panel->getLocalBounds(),true,1.5f),*stream));
            configuration=panel->configuration();
        }
        check("pending room panel cannot replace authored graph",!room.adoptIrAsset(0,0,room.graphRevision,asset));
        room.closeEditors();
        check("closing room design releases pending authoring gate",!room.irImportPending&&!room.authoringBusy());
        check("edited geometry builds and replaces actual original asset",makeRoomIr(configuration,asset,diagnostic)&&room.adoptIrAsset(0,0,room.graphRevision,asset));
        Engine restored; check("generated room session recalls without external assets",restored.loadSession(room.engine.session(),room.library).isEmpty()&&!restored.hasMissing());
        check("generated room playable session artifact writes",directory.getChildFile("room-scene.aura").replaceWithText(juce::JSON::toString(room.engine.session())));
        auto* roomOriginal=dynamic_cast<MatrixIrProcessor*>(room.engine.lanes[0]->slots[0]->processor.get());
        auto* recalled=dynamic_cast<MatrixIrProcessor*>(restored.lanes[0]->slots[0]->processor.get());
        IrAssetCodec::Digest a{},b{};
        check("room recall preserves exact generated matrix identity",roomOriginal&&recalled&&IrAssetCodec::identity(roomOriginal->originalAsset(),a,diagnostic)&&IrAssetCodec::identity(recalled->originalAsset(),b,diagnostic)&&a==b);
        if(roomOriginal) roomOriginal->setParameterPlain("mix",37);
        room.showRoomDesigner(0,0,room.graphRevision);
        panel=room.roomDesigner.get();
        check("reopened edited room restores saved depth and seat",panel&&panel->configuration().depthMetres==8&&panel->configuration().listenerDistanceMetres==4);
        room.closeEditors();
        check("room re-embed preserves current dry wet choice",room.adoptIrAsset(0,0,room.graphRevision,asset)
            &&dynamic_cast<MatrixIrProcessor*>(room.engine.lanes[0]->slots[0]->processor.get())->wetMixPercent()==37);
        RoomSceneConfig fractional;fractional.widthMetres=4.53123887;fractional.wallAbsorption=.61234897;
        RoomSceneDesigner exactPanel(fractional,true);
        check("opening editor does not quantize untouched scene controls",exactPanel.configuration().widthMetres==fractional.widthMetres
            &&exactPanel.configuration().wallAbsorption==fractional.wallAbsorption);
    }
    {
        RoomSceneConfig initial;initial.widthMetres=4.53123887;initial.listenerDistanceMetres=2.123487;
        initial.speakerSpacingMetres=1.833417;initial.wallAbsorption=.61234897;
        auto designer=std::make_unique<RoomSceneDesigner>(initial,true);
        auto* surface=designer->findChildWithID("roomPlan");
        auto* distance=dynamic_cast<juce::Slider*>(designer->findChildWithID("roomDistance"));
        auto* spacing=dynamic_cast<juce::Slider*>(designer->findChildWithID("roomSpacing"));
        auto equal=[](const RoomSceneConfig& a,const RoomSceneConfig& b)
        { return a.widthMetres==b.widthMetres&&a.depthMetres==b.depthMetres&&a.listenerDistanceMetres==b.listenerDistanceMetres
            &&a.speakerSpacingMetres==b.speakerSpacingMetres&&a.wallAbsorption==b.wallAbsorption&&a.reflectionAmount==b.reflectionAmount; };
        check("direct room surface is keyboard accessible without changing original values",surface&&surface->getWantsKeyboardFocus()
            &&surface->getExplicitFocusOrder()==9&&equal(designer->configuration(),initial));
        if(surface&&distance&&spacing)
        {
            // World geometry from the documented centered-room model and the
            // displayed viewport, independent of the private event handlers.
            auto location=[&](int target)
            {
                const auto c=designer->configuration();auto area=surface->getLocalBounds().toFloat().reduced(10,8);area.removeFromBottom(18);
                const double ew=std::max(c.widthMetres,c.speakerSpacingMetres+.4),ed=std::max(c.depthMetres,1+c.listenerDistanceMetres+.2);
                const float scale=std::min(area.getWidth()/float(ew),area.getHeight()/float(ed));
                const float x=area.getCentreX()+(target==0?0:float((target==1?-1:1)*c.speakerSpacingMetres/2)*scale);
                const float y=area.getCentreY()-float(ed)*scale/2+float(target==0?1+c.listenerDistanceMetres:1)*scale;
                return std::pair{juce::Point<float>(x,y),scale};
            };
            auto down=location(0).first;const auto time=juce::Time::getCurrentTime();
            auto event=[&](juce::Point<float> point,int modifiers=juce::ModifierKeys::leftButtonModifier)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(modifiers),
                1,0,0,0,0,surface,surface,time,down,time,1,point!=down); };
            surface->mouseDown(event({2,2}));surface->mouseDrag(event(down));surface->mouseUp(event(down));
            surface->mouseDown(event(down,juce::ModifierKeys::rightButtonModifier));surface->mouseDrag(event(down.translated(0,20)));surface->mouseUp(event(down));
            surface->mouseDown(event(down));surface->mouseDrag(event(down.translated(20,0)));surface->mouseUp(event(down));
            check("room background right click and seat horizontal drag preserve exact non-grid draft",equal(designer->configuration(),initial));
            surface->mouseDown(event(down));
            surface->mouseDrag(event(down.translated(0,location(0).second*.25f)));
            surface->mouseDrag(event(down));
            check("returning the seat to its press position restores exact recalled geometry",equal(designer->configuration(),initial));
            surface->mouseDrag(event(down.translated(0,location(0).second*.25f)));surface->mouseUp(event(down));
            auto candidate=designer->configuration();
            check("seat drag updates actual distance slider only",std::abs(candidate.listenerDistanceMetres-initial.listenerDistanceMetres-.25)<1e-6
                &&candidate.listenerDistanceMetres==distance->getValue()&&candidate.speakerSpacingMetres==initial.speakerSpacingMetres
                &&candidate.widthMetres==initial.widthMetres&&candidate.wallAbsorption==initial.wallAbsorption);
            down=location(2).first;surface->mouseDown(event(down));surface->mouseDrag(event(down.translated(location(2).second*.1f,0)));surface->mouseUp(event(down));
            candidate=designer->configuration();
            check("speaker drag adjusts symmetric pair through actual spacing slider",std::abs(candidate.speakerSpacingMetres-initial.speakerSpacingMetres-.2)<1e-6
                &&candidate.speakerSpacingMetres==spacing->getValue()&&candidate.widthMetres==initial.widthMetres&&candidate.wallAbsorption==initial.wallAbsorption);
            down=location(0).first;surface->mouseDown(event(down));
            const auto beforeFine=designer->configuration();auto finePoint=down.translated(0,10);
            surface->mouseDrag(event(finePoint,juce::ModifierKeys::leftButtonModifier|juce::ModifierKeys::shiftModifier));
            check("room Shift transition reanchors without a value jump",equal(designer->configuration(),beforeFine));
            surface->mouseDrag(event(finePoint.translated(0,location(0).second),juce::ModifierKeys::leftButtonModifier|juce::ModifierKeys::shiftModifier));surface->mouseUp(event(finePoint));
            check("room Shift drag moves one tenth of the world distance",std::abs(designer->configuration().listenerDistanceMetres-beforeFine.listenerDistanceMetres-.1)<1e-6);
            surface->keyPressed(juce::KeyPress('R'));const double beforeKey=spacing->getValue();
            surface->keyPressed(juce::KeyPress(juce::KeyPress::rightKey,juce::ModifierKeys::shiftModifier,0));
            const auto beforeShortcut=designer->configuration();
            check("room keyboard fine speaker movement preserves application shortcuts",std::abs(spacing->getValue()-beforeKey-.001)<1e-12
                &&!surface->keyPressed(juce::KeyPress(juce::KeyPress::rightKey,juce::ModifierKeys::ctrlModifier,0))&&equal(designer->configuration(),beforeShortcut));
            down=location(0).first;surface->mouseDown(event(down));designer->setSize(1005,336);surface->mouseDrag(event(down.translated(0,20)));surface->mouseUp(event(down));
            check("room resize cancels a pending old-coordinate drag",equal(designer->configuration(),beforeShortcut));
            down=location(0).first;surface->mouseDown(event(down));surface->setVisible(false);surface->mouseDrag(event(down.translated(0,20)));surface->mouseUp(event(down));
            surface->mouseDown(event(down));surface->mouseDrag(event(down.translated(0,20)));surface->setVisible(true);
            check("hidden room surface cannot retain or begin a drag",equal(designer->configuration(),beforeShortcut));
            down=location(0).first;surface->mouseDown(event(down));distance->setValue(1.1,juce::sendNotificationSync);surface->mouseDrag(event(down.translated(0,20)));surface->mouseUp(event(down));
            check("manual room knob edit cancels the earlier pointer gesture",designer->configuration().listenerDistanceMetres==1.1);
            dynamic_cast<juce::Slider*>(designer->findChildWithID("roomWidth"))->setValue(3,juce::sendNotificationSync);
            dynamic_cast<juce::Slider*>(designer->findChildWithID("roomDepth"))->setValue(3,juce::sendNotificationSync);
            down=location(0).first;surface->mouseDown(event(down));surface->mouseDrag(event(down.translated(0,10000)));surface->mouseUp(event(down));
            down=location(2).first;surface->mouseDown(event(down));surface->mouseDrag(event(down.translated(10000,0)));surface->mouseUp(event(down));
            candidate=designer->configuration();
            check("direct room movement stays inside actual wall margins",std::abs(candidate.listenerDistanceMetres-1.8)<1e-12&&std::abs(candidate.speakerSpacingMetres-2.6)<1e-12);
            RoomSceneConfig applied;bool received=false;designer->onApply=[&](RoomSceneConfig c){applied=c;received=true;};
            auto* apply=dynamic_cast<juce::TextButton*>(designer->findChildWithID("roomApply"));
            if(apply)apply->onClick();down=location(0).first;surface->mouseDown(event(down));surface->mouseDrag(event(down.translated(0,-20)));
            check("embedding captures exact manipulated draft and disables late edits",received&&equal(applied,candidate)&&!surface->isEnabled()&&equal(designer->configuration(),candidate));
            designer->showFailure("Owned validation fixture");
            check("room failure restores controls with exact edited values",surface->isEnabled()&&equal(designer->configuration(),candidate));
            auto saveImage=[&](const char* name)
            { auto stream=directory.getChildFile(name).createOutputStream();juce::PNGImageFormat png;return stream&&png.writeImageToStream(designer->createComponentSnapshot(designer->getLocalBounds(),true,1.5f),*stream); };
            check("direct room native screen image writes",saveImage("room-direct.png"));
            designer->setSize(720,180);
            check("compact room keeps knobs while hidden plan cannot edit",!surface->isVisible()&&equal(designer->configuration(),candidate)&&saveImage("room-direct-compact.png"));
            IrAsset asset,original;std::string error;
            check("directly edited room regenerates different actual response",makeRoomIr(applied,asset,error)&&makeRoomIr(initial,original,error)&&asset.matrix!=original.matrix);
            auto authored=std::make_unique<RackView>(true);
            check("direct room candidate embeds through normal stopped graph admission",authored->adoptIrAsset(0,-1,authored->graphRevision,asset));
            const auto node=authored->engine.lanes[0]->slots[0]->instanceId;
            check("direct room candidate connects without an alternate audio path",authored->engine.setRoutingConnections({{"INPUT",0,node,0,0},{"INPUT",1,node,1,0},{node,0,"OUTPUT",0,0},{node,1,"OUTPUT",1,0}}).isEmpty());
            auto restored=std::make_unique<ProcessGraph>();const auto document=authored->engine.session();
            check("direct room saved graph reloads embedded IR without external files",restored->loadSession(document,authored->library).isEmpty()&&!restored->hasMissing()
                &&directory.getChildFile("room-direct.aura").replaceWithText(juce::JSON::toString(document)));
            restored->protection=false;const bool ready=restored->prepare(48000,256).isEmpty();double maximum=0;bool finite=true;
            if(ready)for(int block=0;block<40;++block)
            {
                std::array<float,256> l{},r{},outL{},outR{};if(block==0)l[0]=.1f;
                const float* input[]{l.data(),r.data()};float* output[]{outL.data(),outR.data()};restored->process(input,2,output,2,256);
                for(int n=0;n<256;++n)
                {
                    const int at=block*256+n-256;
                    const double expectedL=at>=0&&size_t(at)<asset.matrix[0].size()?.1*asset.matrix[0][size_t(at)]:0;
                    const double expectedR=at>=0&&size_t(at)<asset.matrix[2].size()?.1*asset.matrix[2][size_t(at)]:0;
                    finite&=std::isfinite(outL[size_t(n)])&&std::isfinite(outR[size_t(n)]);
                    maximum=std::max({maximum,std::abs(outL[size_t(n)]-expectedL),std::abs(outR[size_t(n)]-expectedR)});
                }
            }
            restored->stop();
            check("dragged saved room renders its actual four-path impulse response",ready&&restored->pdcLatency==256&&finite&&maximum<2e-6);
        }
    }
    auto* report=new juce::DynamicObject(); report->setProperty("count",cases.size()); report->setProperty("failed",failed); report->setProperty("cases",juce::var(cases)); report->setProperty("fixtureDirectory",directory.getFullPathName());
    return juce::var(report);
}
}
