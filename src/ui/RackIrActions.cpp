#include "RackView.h"
#include "IrResponseView.h"
#include "RoomSceneDesigner.h"
#include "audio/MatrixIrProcessor.h"
#include "audio/MachineStorage.h"
#include "audio/SampleRates.h"
#include <cmath>

namespace aura
{
namespace
{
Lane& irLane(RackView& rack, int lane) { return lane < 0 ? rack.engine.master : *rack.engine.lanes[size_t(lane)]; }
bool readWav(const juce::File& file, juce::MemoryBlock& bytes, juce::String& error)
{
    auto stream = file.createInputStream();
    if (!stream || file.getSize() <= 0 || file.getSize() > int64_t(IrAssetCodec::maxBytes))
    { error = "Choose a WAV file no larger than 8 MiB."; return false; }
    // A file can change after the size check: the read itself is bounded too.
    stream->readIntoMemoryBlock(bytes, IrAssetCodec::maxBytes + 1);
    if (bytes.getSize() == 0 || bytes.getSize() > IrAssetCodec::maxBytes || !stream->isExhausted())
    { error = "WAV read failed or exceeded the 8 MiB limit."; return false; }
    return true;
}
std::span<const uint8_t> span(const juce::MemoryBlock& b) { return {static_cast<const uint8_t*>(b.getData()), b.getSize()}; }
class IrDetailsWindow final : public juce::DialogWindow
{
public:
    IrDetailsWindow(const juce::String& text, const IrAsset* asset, const juce::String& processing, std::function<void()> replace)
        : DialogWindow("Matrix IR / speaker and room response", hifi::base, true)
    { setUsingNativeTitleBar(true); setContentOwned(new IrResponseView(text, asset, processing, std::move(replace)), true); centreWithSize(880,770); setVisible(true); }
    void closeButtonPressed() override { setVisible(false); }
};
}
void RackView::importIr(int lane, int slot, const juce::String& anchor, std::function<bool()> targetValid, const juce::String& replacementId, int requestedPort)
{
    if (authoringFinished || authoringBusy() || !validCreationLane(lane) || (slot>=0 && !validSlot(lane,slot))
        || (targetValid && !targetValid())
        || (replacementId.isNotEmpty() && !machineReplacementTarget(lane,slot,graphRevision,replacementId))) return;
    if (engine.running) { notice = "Stop playback before importing or replacing an IR."; repaint(); return; }
    const auto revision = graphRevision;
    if (anchor.isNotEmpty())
    {
        notice = irInsertTargetError(anchor, revision, requestedPort);
        if (notice.isNotEmpty()) { repaint(); return; }
    }
    juce::PopupMenu menu;
    menu.addItem(4, juce::String::fromUTF8("设计虚拟房间…"));
    menu.addSeparator();
    menu.addSectionHeader(juce::String::fromUTF8("从 WAV 导入"));
    menu.addItem(3, juce::String::fromUTF8("单个文件 · 单声道共用或立体声左右独立"));
    menu.addItem(5, juce::String::fromUTF8("两个单声道文件 · 分别校正左、右声道"));
    menu.addSectionHeader(juce::String::fromUTF8("矩阵响应"));
    menu.addItem(1, juce::String::fromUTF8("一个四声道文件 · LL / LR / RL / RR"));
    menu.addItem(2, juce::String::fromUTF8("两个立体声文件 · 左声源 LL / RL，右声源 LR / RR"));
    juce::Component::SafePointer<RackView> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withParentComponent(this), [safe,lane,slot,revision,anchor,targetValid,replacementId,requestedPort](int choice)
    {
        if (!safe || safe->authoringFinished || safe->authoringBusy() || safe->graphRevision!=revision || !safe->validCreationLane(lane) || (slot>=0&&!safe->validSlot(lane,slot)) || (choice<1||choice>5)) return;
        if (targetValid && !targetValid()) return;
        if (replacementId.isNotEmpty() && !safe->machineReplacementTarget(lane,slot,revision,replacementId)) return;
        if (anchor.isNotEmpty() && safe->irInsertTargetError(anchor, revision, requestedPort).isNotEmpty()) return;
        if (choice==4) { safe->showRoomDesigner(lane,slot,revision,anchor,replacementId,requestedPort); return; }
        safe->irImportPending=true; safe->chooseIrFile(lane,slot,revision,choice==2,{},choice==3,choice==5,anchor,replacementId,requestedPort);
    });
}
void RackView::showRoomDesigner(int lane,int slot,uint64_t revision,const juce::String& anchor,const juce::String& replacementId, int requestedPort)
{
    if(roomDesigner || authoringFinished || authoringBusy() || engine.running || graphRevision!=revision || !validCreationLane(lane)
        || (slot>=0&&!validSlot(lane,slot)) || (anchor.isNotEmpty() && irInsertTargetError(anchor,revision, requestedPort).isNotEmpty())
        || (replacementId.isNotEmpty() && !machineReplacementTarget(lane,slot,revision,replacementId))) return;
    RoomSceneConfig initial; bool recalled=false;
    if(slot>=0 && replacementId.isEmpty())
        if(auto* processor=dynamic_cast<MatrixIrProcessor*>(irLane(*this,lane).slots[size_t(slot)]->processor.get()))
            recalled=recallRoomScene(processor->originalAsset(),initial);
    auto panel=std::make_unique<RoomSceneDesigner>(initial,recalled);
    juce::Component::SafePointer<RoomSceneDesigner> panelSafe(panel.get());
    juce::Component::SafePointer<RackView> safe(this);
    panel->onCancel=[safe,panelSafe]
    {
        juce::MessageManager::callAsync([safe,panelSafe]
        { if(safe && panelSafe && safe->roomDesigner.get()==panelSafe.getComponent()) safe->closeRoomDesigner(); });
    };
    panel->onApply=[safe,panelSafe,lane,slot,revision,anchor,replacementId,requestedPort](RoomSceneConfig configuration)
    {
        juce::MessageManager::callAsync([safe,panelSafe,lane,slot,revision,configuration,anchor,replacementId,requestedPort]
        {
            if(!safe || !panelSafe || safe->roomDesigner.get()!=panelSafe.getComponent()) return;
            IrAsset candidate; std::string error;
            bool made=false;
            { Activity activity(*safe); made=makeRoomIr(configuration,candidate,error); }
            if(!made)
            {
                safe->notice="Room design failed: "+juce::String(error);
                panelSafe->showFailure(safe->notice); safe->repaint(); return;
            }
            // Keep the draft alive during admission, while releasing only its
            // own busy gate. On refusal it returns with the exact edited values.
            auto previousFocus=safe->roomPreviousFocus;
            auto held=std::move(safe->roomDesigner); safe->irImportPending=false;
            const bool adopted=safe->adoptIrAsset(lane,slot,revision,candidate,anchor,replacementId,requestedPort);
            if(!safe) return;
            safe->roomPreviousFocus=previousFocus;
            if(!adopted)
            {
                safe->roomDesigner=std::move(held); safe->irImportPending=true;
                safe->notice="Room response not adopted: "+safe->notice;
                panelSafe->showFailure(safe->notice); safe->resized(); safe->repaint();
                if(safe->isShowing()) panelSafe->focusFirstControl();
                return;
            }
            held.reset(); safe->closeRoomDesigner();
        });
    };
    roomPreviousFocus=juce::Component::getCurrentlyFocusedComponent();
    irImportPending=true;
    addAndMakeVisible(*panel); roomDesigner=std::move(panel);
    if(!machineEditor) machineCabinetHeight=-1;
    resized(); repaint();
    if(isShowing()) panelSafe->focusFirstControl();
}
void RackView::chooseIrFile(int lane, int slot, uint64_t revision, bool pair, const juce::File& left, bool independent, bool separateMono, const juce::String& anchor, const juce::String& replacementId, int requestedPort)
{
    if (authoringFinished || graphRevision!=revision || !validCreationLane(lane) || (slot>=0&&!validSlot(lane,slot))
        || (anchor.isNotEmpty() && irInsertTargetError(anchor,revision, requestedPort).isNotEmpty())
        || (replacementId.isNotEmpty() && !machineReplacementTarget(lane,slot,revision,replacementId))) { irImportPending=false; return; }
    const bool needsSecond = pair || separateMono;
    const auto title = separateMono ? (left.getFullPathName().isEmpty() ? juce::String::fromUTF8("左声道 L 校正：选择单声道 WAV") : juce::String::fromUTF8("右声道 R 校正：选择单声道 WAV")) : independent ? juce::String::fromUTF8("选择校正 WAV · 单声道共用或立体声左右独立") : !pair ? juce::String::fromUTF8("选择四声道矩阵 WAV · LL / LR / RL / RR")
        : left.getFullPathName().isEmpty() ? juce::String::fromUTF8("选择第一个立体声 WAV · 左声源 LL / RL") : juce::String::fromUTF8("选择第二个立体声 WAV · 右声源 LR / RR");
    irChooser=std::make_unique<juce::FileChooser>(title,juce::File::getSpecialLocation(juce::File::userDocumentsDirectory),"*.wav");
    juce::Component::SafePointer<RackView> safe(this);
    irChooser->launchAsync(juce::FileBrowserComponent::openMode|juce::FileBrowserComponent::canSelectFiles,
        [safe,lane,slot,revision,pair,left,independent,separateMono,needsSecond,anchor,replacementId,requestedPort](const juce::FileChooser& chooser)
    {
        if (!safe) return;
        if (safe->authoringFinished || safe->graphRevision!=revision || !safe->validCreationLane(lane) || (slot>=0&&!safe->validSlot(lane,slot))
            || (anchor.isNotEmpty() && safe->irInsertTargetError(anchor,revision, requestedPort).isNotEmpty())
            || (replacementId.isNotEmpty() && !safe->machineReplacementTarget(lane,slot,revision,replacementId)))
        { safe->irImportPending=false; return; }
        const auto file=chooser.getResult();
        if (file.getFullPathName().isEmpty()) { safe->irImportPending=false; safe->notice="IR import cancelled. Graph unchanged."; safe->repaint(); return; }
        if (needsSecond&&left.getFullPathName().isEmpty())
        {
            // Replacing FileChooser inside its own callback would destroy it.
            juce::MessageManager::callAsync([safe,lane,slot,revision,file,pair,independent,separateMono,anchor,replacementId,requestedPort] { if(safe) safe->chooseIrFile(lane,slot,revision,pair,file,independent,separateMono,anchor,replacementId,requestedPort); });
            return;
        }
        safe->irImportPending=false;
        safe->adoptIrFiles(lane,slot,revision,needsSecond?left:file,needsSecond?file:juce::File{},pair,independent,separateMono,anchor,replacementId,requestedPort);
    });
}
bool RackView::adoptIrFiles(int lane, int slot, uint64_t revision, const juce::File& left, const juce::File& right, bool pair, bool independent, bool separateMono, const juce::String& anchor, const juce::String& replacementId, int requestedPort)
{
    if ((pair && independent) || (separateMono && (pair || independent)) || authoringFinished || activityDepth || scanBusy || irImportPending || engine.running || graphRevision!=revision || !validCreationLane(lane)
        || (slot>=0&&(!validSlot(lane,slot)||(replacementId.isEmpty() && irLane(*this,lane).slots[size_t(slot)]->builtin!="matrix-ir")))
        || (replacementId.isNotEmpty() && !machineReplacementTarget(lane,slot,revision,replacementId)))
    { notice="IR target changed or is busy. Retry from the current graph."; repaint(); return false; }
    const bool needsSecond = pair || separateMono;
    if (left.getFullPathName().isEmpty() || (needsSecond&&right.getFullPathName().isEmpty())) return false;
    if (anchor.isNotEmpty())
    {
        notice=irInsertTargetError(anchor,revision, requestedPort);
        if (notice.isNotEmpty()) { repaint(); return false; }
    }
    else if (slot<0&&validLane(lane)&&irLane(*this,lane).slots.size()>=Engine::maxSlots) { notice="This chain already has eight effects."; repaint(); return false; }
    try
    {
        IrAsset candidate;
        {
            Activity activity(*this);
            juce::MemoryBlock a,b; juce::String readError;
            if (!readWav(left,a,readError))
            { notice=(separateMono?juce::String::fromUTF8("左声道 L 文件："):juce::String{})+readError; repaint(); return false; }
            if (needsSecond&&!readWav(right,b,readError))
            { notice=(separateMono?juce::String::fromUTF8("右声道 R 文件："):juce::String{})+readError; repaint(); return false; }
            std::string error;
            IrAsset::Metadata metadata{(left.getFileNameWithoutExtension()+(separateMono?" / "+right.getFileNameWithoutExtension():juce::String{})).toStdString(),
                (left.getFullPathName()+(needsSecond?" | "+right.getFullPathName():juce::String{})
                    +((independent||separateMono)?" | Independent L/R correction; no cross paths":juce::String{})).toStdString(),""};
            const bool imported=separateMono?IrAssetCodec::importIndependentPair(span(a),span(b),metadata,candidate,error)
                :independent?IrAssetCodec::importIndependentWav(span(a),metadata,candidate,error)
                :pair?IrAssetCodec::importStereoPair(span(a),span(b),metadata,candidate,error)
                                    :IrAssetCodec::importMatrixWav(span(a),metadata,candidate,error);
            if (!imported)
            {
                notice=separateMono ? juce::String::fromUTF8("L / R 校正导入失败：")+juce::String(error)
                    +juce::String::fromUTF8(" · 请核对两份单声道 WAV 的采样率和样本数一致。")
                    :"IR import failed: "+juce::String(error);
                repaint(); return false;
            }
        }
        return adoptIrAsset(lane,slot,revision,candidate,anchor,replacementId,requestedPort);
    }
    catch (const std::exception& e) { notice="IR import failed: "+juce::String(e.what()); repaint(); return false; }
}
bool RackView::adoptIrAsset(int lane,int slot,uint64_t revision,const IrAsset& candidate,const juce::String& anchor,const juce::String& replacementId, int requestedPort)
{
    if (authoringFinished || authoringBusy() || engine.running || graphRevision!=revision || !validCreationLane(lane)
        || (slot>=0 && (!validSlot(lane,slot) || (replacementId.isEmpty() && irLane(*this,lane).slots[size_t(slot)]->builtin!="matrix-ir")))
        || (replacementId.isNotEmpty() && (!anchor.isEmpty() || !machineReplacementTarget(lane,slot,revision,replacementId))))
    { notice="IR target changed or is busy. Retry from the current graph."; repaint(); return false; }
    if (anchor.isNotEmpty())
    {
        notice=irInsertTargetError(anchor,revision, requestedPort);
        if (notice.isNotEmpty()) { repaint(); return false; }
    }
    else if (slot<0 && validLane(lane) && irLane(*this,lane).slots.size()>=Engine::maxSlots)
    { notice="This chain already has eight effects."; repaint(); return false; }
    try
    {
        std::unique_ptr<Slot> replacement;
        {
            Activity activity(*this); std::string error;
            replacement=library.builtin("matrix-ir");
            auto* processor=dynamic_cast<MatrixIrProcessor*>(replacement->processor.get());
            if (!processor || !processor->setOriginalAsset(candidate,error)) { notice="IR configuration failed: "+juce::String(error); repaint(); return false; }
            if(slot>=0 && replacementId.isEmpty())
                if(auto* previous=dynamic_cast<MatrixIrProcessor*>(irLane(*this,lane).slots[size_t(slot)]->processor.get()))
                {
                    processor->setParameterPlain("mix",previous->wetMixPercent());
                    processor->setParameterPlain("trim",previous->outputTrimDb());
                }
            if (replacementId.isEmpty())
            {
                ProcessGraph admission;
                admission.lanes[0]->slots.push_back(std::move(replacement));
                auto preparation=admission.setOversamplingFactor(engine.getOversamplingFactor());
                if(preparation.isEmpty()) preparation=admission.prepare(requestedRate,requestedBlock);
                admission.release();
                replacement=std::move(admission.lanes[0]->slots[0]);
                if(preparation.isNotEmpty()) { notice="IR cannot run at the selected rate/buffer: "+preparation; repaint(); return false; }
                if (slot>=0)
                {
                    auto& old=*irLane(*this,lane).slots[size_t(slot)]; replacement->sessionRecord=old.sessionRecord.clone();
                    replacement->bypass=old.bypass.load();
                    replacement->nodeGainDb=old.nodeGainDb.load();
                    replacement->hostMix=old.hostMix.load();
                    if (old.identity.isObject())
                    {
                        auto retained=old.identity.clone();
                        for (const auto& key : {"format","kind","value","builtinVersion"}) retained.getDynamicObject()->setProperty(key,replacement->identity[key].clone());
                        replacement->identity=std::move(retained);
                    }
                    if (old.locator.isObject())
                    {
                        auto retained=old.locator.clone();
                        for (const auto& key : {"platform","path","sourceBundle","architecture"}) retained.getDynamicObject()->setProperty(key,replacement->locator[key].clone());
                        replacement->locator=std::move(retained);
                    }
                }
                juce::String captureError;
                if (anchor.isEmpty() && engine.previewSlotEdit(lane,slot,*replacement,&captureError).isVoid())
                { notice="IR was not adopted: "+captureError; repaint(); return false; }
            }
        }
        if (replacementId.isNotEmpty()) return adoptMachineReplacement(lane,slot,revision,replacementId,std::move(replacement));
        if (anchor.isNotEmpty())
        {
            const auto error=insertConfiguredIr(anchor,revision,std::move(replacement),requestedPort);
            notice=error.isEmpty()?juce::String("IR embedded and connected in the session. Playback remains stopped."):"IR was not adopted: "+error;
            repaint(); return error.isEmpty();
        }
        bool adopted=false; juce::String adoptedId;
        mutateGraph([&]
        {
            const auto routes=engine.routingConnections();
            machineStorage::Claim storage(engine,lane);
            if(!storage) { notice="Cannot allocate machine storage."; return; }
            auto& slots=irLane(*this,storage.lane()).slots;
            if(slot<0) slots.reserve(slots.size()+1);
            if(lane==machineStorage::newLane && !engine.hasExplicitRouting())
            { const auto error=engine.setRoutingConnections(routes); if(error.isNotEmpty()) { notice=error; return; } }
            adoptedId=replacement->instanceId;
            if (slot>=0) slots[size_t(slot)]=std::move(replacement);
            else slots.push_back(std::move(replacement));
            adopted=true; storage.commit();
        });
        if(adopted && slot<0) revealNewMachine(adoptedId);
        if(adopted) notice="IR embedded in the session. Playback remains stopped; processing history will restart.";
        repaint(); return adopted;
    }
    catch (const std::exception& e) { notice="IR import failed: "+juce::String(e.what()); repaint(); return false; }
}
juce::String RackView::irDetails(int lane, int slot, juce::String* processingSummary) const
{
    if (processingSummary) *processingSummary = juce::String::fromUTF8("处理格式待确认");
    if (!validSlot(lane,slot)) return "IR target unavailable.";
    const auto& node=*(lane<0?engine.master.slots[size_t(slot)]:engine.lanes[size_t(lane)]->slots[size_t(slot)]);
    const auto* processor=dynamic_cast<MatrixIrProcessor*>(node.processor.get());
    if (!processor) return "Missing or damaged Matrix IR\n\n"+node.error+"\n\nOriginal state remains embedded until a valid replacement succeeds.";
    const auto& asset=processor->originalAsset(); IrAssetCodec::Digest hash{}; std::string error;
    if(!IrAssetCodec::identity(asset,hash,error)) return "Invalid original IR: "+juce::String(error);
    juce::String content; for(auto byte:hash) content+=juce::String::toHexString(int(byte)).paddedLeft('0',2);
    juce::String text="ORIGINAL / EMBEDDED\n"+juce::String(asset.metadata.title)+"\n\nSource rate: "+juce::String(asset.sourceRate)+" Hz\nSamples per path: "+juce::String(int64_t(asset.matrix[0].size()))
        +"\nMatrix paths: LL / LR / RL / RR\nProvenance: "+juce::String(asset.metadata.provenance)+"\nLicense: "+(asset.metadata.license.empty()?juce::String("Not supplied"):juce::String(asset.metadata.license))+"\nContent SHA-256: "+content;
    IrResampler::Result derived;
    const double processingRate=requestedProcessingRate();
    if(supportedInternalProcessingSampleRate(processingRate))
    {
        if(IrResampler::convert(asset.matrix,asset.sourceRate,uint32_t(processingRate),derived,error))
        {
            if (processingSummary) *processingSummary = juce::String(processingRate,0) + " Hz / MACHINE PDC " + juce::String(256+int(derived.additionalLatencySamples))
                + juce::String::fromUTF8(" 内部帧 / ") + juce::String((256+derived.additionalLatencySamples)*1000.0/processingRate,2) + " ms";
            text+="\n\nPROCESSING AT "+juce::String(processingRate,0)+" Hz\nBase/output request: "+juce::String(requestedRate,0)+" Hz / "+juce::String(engine.getOversamplingFactor())+"x\nMachine PDC: "+juce::String(256+int(derived.additionalLatencySamples))+" internal samples ("+juce::String((256+derived.additionalLatencySamples)*1000.0/processingRate,2)+" ms)\nResponse support: "+juce::String(int64_t(256+derived.matrix[0].size()-1))+" internal samples";
        }
        else text+="\n\nSelected processing rate unavailable: "+juce::String(error);
    }
    else text+="\n\nMatrix IR supports 44.1 / 48 / 88.2 / 96 / 176.4 / 192 / 352.8 / 384 kHz internal processing.";
    return text+"\n\nWAVs are decoded into the session; reopening does not require the source files. No IR normalization or trimming. Replacing an IR resets history while stopped.";
}
void RackView::showIrDetails(int lane, int slot)
{
    if(authoringFinished||!validSlot(lane,slot)) return;
    const auto revision=graphRevision; juce::Component::SafePointer<RackView> safe(this);
    const auto* processor = dynamic_cast<const MatrixIrProcessor*>(irLane(*this,lane).slots[size_t(slot)]->processor.get());
    const auto* asset = processor && processor->isConfigured() ? &processor->originalAsset() : nullptr;
    juce::String processing;
    const auto text = irDetails(lane, slot, &processing);
    irDetailsWindow=std::make_unique<IrDetailsWindow>(text,asset,processing,[safe,lane,slot,revision]
    {
        juce::MessageManager::callAsync([safe,lane,slot,revision]
        { if(safe&&!safe->authoringFinished&&safe->graphRevision==revision&&safe->validSlot(lane,slot)) safe->importIr(lane,slot); });
    });
    irDetailsWindow->setLookAndFeel(&skin);
}
}
