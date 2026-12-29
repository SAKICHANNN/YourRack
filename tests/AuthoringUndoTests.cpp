#include "ui/RackView.h"
#include "audio/MatrixIrProcessor.h"
#include "ui/SignalCabinet.h"
#include "ui/EqTextPastePanel.h"
#include "ui/BuiltinEditor.h"
#include "audio/ColorProcessor.h"
#include <stdexcept>
#include <tuple>
#include <windows.h>

namespace aura
{
namespace
{
juce::String saved(ProcessGraph& graph)
{
    juce::String error;
    const auto document = graph.session(&error);
    return error.isEmpty() && document.isObject() ? juce::JSON::toString(document, true) : juce::String();
}
ProcessGraph::RestoreRequirements required(const ProcessGraph& graph)
{
    ProcessGraph::RestoreRequirements result;
    const auto mask = [](const Lane& lane)
    {
        std::vector<bool> values;
        for (const auto& slot : lane.slots) values.push_back(bool(slot->processor));
        return values;
    };
    for (const auto& lane : graph.lanes) result.lanes.push_back(mask(*lane));
    result.master = mask(graph.master);
    return result;
}
std::unique_ptr<Slot> trim(PluginLibrary& library, float gain)
{
    auto slot = library.builtin("Trim");
    auto* effect = dynamic_cast<Builtin*>(slot->processor.get());
    *effect->amount = gain;
    return slot;
}
void makeUnavailable(juce::var document)
{
    auto slot = document["lanes"][0]["slots"][0];
    slot.getDynamicObject()->setProperty("builtin", "undo-unavailable-fixture");
    slot["identity"].getDynamicObject()->setProperty("value", "undo-unavailable-fixture");
}
class CaptureFailure final : public EffectBase
{
public:
    const juce::String getName() const override { return "Undo capture failure fixture"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock&) override { throw std::runtime_error("fixture capture failure"); }
    void setStateInformation(const void*, int) override {}
};
class CaptureCallback final : public EffectBase
{
public:
    std::function<void()> onCapture;
    const juce::String getName() const override { return "Undo capture callback fixture"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock& block) override
    {
        if (onCapture) onCapture();
        const float value = .5f; block.replaceAll(&value, sizeof(value));
    }
    void setStateInformation(const void*, int) override {}
};
class ShortcutFocusProcessor final : public EffectBase
{
public:
    ShortcutFocusProcessor() { addParameter(value = new juce::AudioParameterFloat("focus-value", "Value", 0.0f, 1.0f, .5f)); }
    const juce::String getName() const override { return "Generic shortcut focus fixture"; }
    bool hasEditor() const override { return false; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock& block) override { const float v = value->get(); block.replaceAll(&v, sizeof(v)); }
    void setStateInformation(const void* data, int size) override
    { if (size == sizeof(float)) { float v; std::memcpy(&v, data, sizeof(v)); value->setValueNotifyingHost(v); } }
    juce::AudioParameterFloat* value = nullptr;
};
bool dispatchPostedAction()
{
    auto completed = std::make_shared<bool>(false);
    if (!juce::MessageManager::callAsync([completed] { *completed = true; })) return false;
    MSG message{};
    const auto deadline = GetTickCount64() + 2000;
    while (!*completed && GetTickCount64() < deadline)
    {
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        { if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); } }
        else Sleep(1);
    }
    return *completed;
}
SignalCabinet* findCabinet(juce::Component& root)
{
    if (auto* cabinet = dynamic_cast<SignalCabinet*>(&root)) return cabinet;
    for (auto* child : root.getChildren()) if (auto* cabinet = findCabinet(*child)) return cabinet;
    return nullptr;
}
bool framedWiredCabinet(SignalCabinet& cabinet)
{
    // Only the middle bay moves. Compare every face in the cabinet's screen coordinates.
    const auto view = cabinet.viewport.getBounds();
    const auto* input = cabinet.card("INPUT");
    const auto* output = cabinet.card("OUTPUT");
    for (const auto* rail : {input, output})
        if (!rail || !rail->isVisible() || rail->face != SignalCabinet::Card::Face::terminal
            || rail->getParentComponent() != &cabinet || !rail->getTransform().isIdentity()
            || !cabinet.getLocalBounds().contains(rail->getBounds())
            || rail->getY() != view.getY() || rail->getHeight() != view.getHeight()) return false;
    if (input->getRight() > view.getX() || output->getX() < view.getRight()) return false;
    juce::Rectangle<int> machines;
    for (const auto& card : cabinet.cards)
    {
        if (card.get() == input || card.get() == output) continue;
        if (!card->isVisible() || card->getParentComponent() != &cabinet.workspace
            || !view.contains(cabinet.getLocalArea(card.get(), card->getLocalBounds()))) return false;
        machines = machines.getUnion(card->getBounds());
    }
    if (machines.isEmpty()) return false;
    // View All reserves 16 pixels per edge and 184 physical pixels for cable slack.
    const auto fit = juce::jmin(1.f, float(view.getWidth() - 32) / machines.getWidth(),
        float(view.getHeight() - 32 - 184) / machines.getHeight());
    return cabinet.isNodeOverview() && cabinet.nodeViewScale() == fit;
}
}
juce::var runAuthoringUndoTests()
{
    juce::var colourQualityFixture;
    juce::Array<juce::var> eqPickerSearches;
    juce::Array<juce::var> cases;
    int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty("name", name); item->setProperty("passed", passed);
        cases.add(juce::var(item)); failed += !passed;
    };
    // Keep these independent racks on the heap. A single optimized test
    // function can otherwise reserve all of their storage in its entry frame.
    // Components and builtin editor panels stay offscreen. No dialog, device
    // or authoring process is opened; FIFO graph callbacks are dispatched.
    {
        const juce::String text("Preamp: -3 dB\nGraphicEQ: 20 -6; 1000 0; 20000 -3\n");
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance; rack.stopTimer(); rack.setSize(1100, 760);
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -6)); rack.rebuild(); rack.showAuthoringNodes(false);
        const auto original = saved(rack.engine); const auto revision = rack.graphRevision;
        const auto windows = juce::TopLevelWindow::getNumTopLevelWindows();
        rack.showEqTextPaste("OUTPUT", revision, text);
        check("paste insert opens a pending service panel in the same cabinet without clipboard access", rack.eqPastePanel
            && rack.eqPastePanel->getParentComponent() == &rack && !rack.eqPastePanel->isOnDesktop()
            && rack.eqImportPending && rack.authoringBusy() && saved(rack.engine) == original
            && juce::TopLevelWindow::getNumTopLevelWindows() == windows);
        if (rack.eqPastePanel) rack.eqPastePanel->onCancel();
        check("paste insert cancel preserves every machine parameter and wire", dispatchPostedAction()
            && !rack.eqPastePanel && !rack.eqImportPending && saved(rack.engine) == original && rack.graphRevision == revision);
        rack.showEqTextPaste("OUTPUT", revision, text);
        if (rack.eqPastePanel) rack.eqPastePanel->onAccept(text, GraphicEqDesign::PhaseMode::minimumPhase);
        check("paste insert accepted callback creates an undoable stopped correction", dispatchPostedAction() && !rack.eqPastePanel
            && !rack.eqImportPending && saved(rack.engine) != original && rack.canUndoStructure() && !rack.engine.running && !rack.engine.device);
        check("paste insert structure Undo restores exact previous chain", rack.undoLastStructureEdit().isEmpty() && saved(rack.engine) == original);
        rack.showEqTextPaste("OUTPUT", rack.graphRevision, text);
        const auto beforeStale = saved(rack.engine); ++rack.graphRevision;
        if (rack.eqPastePanel) rack.eqPastePanel->onAccept(text, GraphicEqDesign::PhaseMode::linearPhase);
        check("paste insert stale graph cannot adopt text or lose current tuning", dispatchPostedAction()
            && !rack.eqPastePanel && !rack.eqImportPending && saved(rack.engine) == beforeStale);
        rack.showEqTextPaste("OUTPUT", rack.graphRevision, text);
        std::function<void(juce::String, GraphicEqDesign::PhaseMode)> stale;
        if (rack.eqPastePanel) stale = rack.eqPastePanel->onAccept;
        ++rack.eqPasteRequest; rack.eqPastePanel.reset(); rack.eqImportPending = false;
        if (stale) stale(text, GraphicEqDesign::PhaseMode::minimumPhase);
        check("paste insert obsolete panel callback is inert", dispatchPostedAction() && saved(rack.engine) == beforeStale && !rack.eqPastePanel);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.setSize(1100, 760);
        // This deletion fixture needs alternative branches. The product now
        // starts with one branch; retain the original three-branch scenario.
        while (rack.engine.lanes.size() < 3) { rack.engine.addLane(); rack.engine.lanes.back()->mute = true; }
        auto node = trim(rack.library, -6.0f); node->bypass = true;
        rack.engine.lanes[0]->slots.push_back(std::move(node)); rack.rebuild();
        const auto original = saved(rack.engine);
        rack.deleteSlot(0, 0);
        const bool dispatched = dispatchPostedAction();
        check("delete callback records one stopped authoring undo", dispatched && rack.canUndoStructure()
            && rack.engine.lanes[0]->slots.empty());
        check("cabinet keyboard delete undo restores actual builtin state and bypass",
            rack.keyPressed(juce::KeyPress('Z', juce::ModifierKeys::commandModifier, 0))
            && !original.isEmpty() && saved(rack.engine) == original
            && dynamic_cast<Builtin*>(rack.engine.lanes[0]->slots[0]->processor.get())->amount->get() == -6.0f
            && rack.engine.lanes[0]->slots[0]->bypass);
        check("undo consumes the single history entry", !rack.canUndoStructure()
            && rack.undoLastStructureEdit().isNotEmpty());
        check("offscreen undo button fits before add bus", !rack.isOnDesktop()
            && rack.undoStructure.isVisible() && rack.undoStructure.getRight() < rack.addBus.getX());
        const auto beforeLaneDelete = saved(rack.engine);
        rack.deleteLane(0);
        const bool laneDeleted = dispatchPostedAction();
        check("populated lane deletion and undo retain settings", laneDeleted && rack.engine.lanes.size() == 2
            && rack.undoLastStructureEdit().isEmpty() && saved(rack.engine) == beforeLaneDelete);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        while (rack.engine.lanes.size() < 3) { rack.engine.addLane(); rack.engine.lanes.back()->mute = true; }
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -9.0f)); rack.rebuild();
        const auto original = saved(rack.engine);
        auto* processor = rack.engine.lanes[0]->slots[0]->processor.get();
        rack.transferSlotNow(0, 0, -1);
        check("cross-lane move uses same processor before undo", rack.canUndoStructure()
            && rack.engine.master.slots[0]->processor.get() == processor);
        check("cross-lane undo restores saved topology and controls", rack.undoLastStructureEdit().isEmpty()
            && saved(rack.engine) == original);
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -3.0f)); rack.rebuild();
        const auto beforeReorder = saved(rack.engine);
        rack.moveSlot(0, 0, 1);
        const bool dispatched = dispatchPostedAction();
        check("reorder action and undo restore insert order", dispatched && rack.canUndoStructure()
            && rack.undoLastStructureEdit().isEmpty() && saved(rack.engine) == beforeReorder);
        const auto beforeCopy = saved(rack.engine);
        rack.copyLaneNow(0);
        check("duplicate records independent muted bus", rack.canUndoStructure() && rack.engine.lanes.size() == 4
            && rack.engine.lanes.back()->mute && !rack.engine.lanes.back()->solo);
        rack.mutateGraph([] {});
        check("no-op keeps prior available undo across graph revision", rack.canUndoStructure());
        check("duplicate undo restores original lane count and settings", rack.undoLastStructureEdit().isEmpty()
            && saved(rack.engine) == beforeCopy);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -6.0f));
        rack.mutateGraph([&] { rack.engine.addLane(); });
        const auto laneCount = rack.engine.lanes.size();
        rack.engine.lanes[0]->gainDb = -11.0f; // Deliberately bypass the known UI invalidation.
        check("later untracked gain edit refuses overwrite", rack.undoLastStructureEdit().isNotEmpty()
            && rack.engine.lanes.size() == laneCount && rack.engine.lanes[0]->gainDb == -11.0f
            && !rack.canUndoStructure());
        rack.mutateGraph([&] { rack.engine.addLane(); });
        const bool protectionDisabled = rack.applyOutputProtectionChoice(1);
        check("known direct control clears undo immediately", protectionDisabled && !rack.canUndoStructure() && !rack.engine.protection);
        rack.mutateGraph([&] { rack.engine.addLane(); });
        rack.activityDepth = 1;
        const auto busyState = saved(rack.engine);
        check("busy undo preserves graph and history", rack.undoLastStructureEdit().isNotEmpty()
            && saved(rack.engine) == busyState && rack.structureUndo != nullptr);
        rack.activityDepth = 0;
        check("undo becomes available after pending activity", rack.canUndoStructure());
        rack.engine.running = true;
        check("running graph refuses undo", !rack.canUndoStructure() && rack.undoLastStructureEdit().isNotEmpty());
        rack.engine.running = false;
        rack.authoringFinished = true;
        check("finished authoring refuses undo", !rack.canUndoStructure() && rack.undoLastStructureEdit().isNotEmpty());
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -6.0f));
        rack.mutateGraph([&] { rack.engine.addLane(); });
        const auto current = saved(rack.engine);
        auto* currentProcessor = rack.engine.lanes[0]->slots[0]->processor.get();
        auto badTarget = juce::JSON::parse(rack.structureUndo->before); makeUnavailable(badTarget);
        rack.structureUndo->before = juce::JSON::toString(badTarget, true);
        check("newly missing undo candidate retains current objects and saved state", rack.undoLastStructureEdit().isNotEmpty()
            && rack.engine.lanes[0]->slots[0]->processor.get() == currentProcessor
            && saved(rack.engine) == current && rack.canUndoStructure() && rack.isEnabled());
        auto malformed = rack.structureUndo->required; malformed.master.push_back(true);
        check("malformed required-live mask fails before publication", rack.engine.restoreSession(badTarget, rack.library, malformed).isNotEmpty()
            && rack.engine.lanes[0]->slots[0]->processor.get() == currentProcessor && saved(rack.engine) == current);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.lanes[0]->slots.push_back(rack.library.builtin("spectral-resonance"));
        const auto current = saved(rack.engine); auto rejected = juce::JSON::parse(current);
        const unsigned char junk[] = {1, 2, 3};
        rejected["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state", juce::MemoryBlock(junk, sizeof(junk)).toBase64Encoding());
        auto* processor = rack.engine.lanes[0]->slots[0]->processor.get();
        check("host-detected state rejection retains working graph", rack.engine.restoreSession(rejected, rack.library, required(rack.engine)).isNotEmpty()
            && rack.engine.lanes[0]->slots[0]->processor.get() == processor && saved(rack.engine) == current);
        ProcessGraph ordinary;
        check("ordinary session loader remains permissive for damaged state", ordinary.loadSession(rejected, rack.library).isEmpty()
            && ordinary.hasMissing());
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -6.0f));
        auto document = rack.engine.session(); makeUnavailable(document);
        check("already-missing fixture opens through normal loader", rack.engine.loadSession(document, rack.library).isEmpty()
            && rack.engine.hasMissing());
        const auto original = saved(rack.engine);
        rack.mutateGraph([&] { rack.engine.master.slots.push_back(trim(rack.library, -3.0f)); });
        check("undo permits pre-existing missing slots and retains their state", rack.undoLastStructureEdit().isEmpty()
            && rack.engine.hasMissing() && saved(rack.engine) == original);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        IrAsset asset; asset.sourceRate = 44100; asset.metadata = {"Undo embedded IR fixture", "synthetic", "test"};
        for (auto& path : asset.matrix) path.resize(17);
        asset.matrix[0][0] = .7f; asset.matrix[1][2] = .13f;
        asset.matrix[2][3] = -.11f; asset.matrix[3][1] = .55f;
        auto node = rack.library.builtin("matrix-ir");
        auto* matrix = dynamic_cast<MatrixIrProcessor*>(node->processor.get()); std::string diagnostic;
        const bool installed = matrix->setOriginalAsset(asset, diagnostic) && matrix->setParameterPlain("mix", 37.0f);
        rack.engine.lanes[0]->slots.push_back(std::move(node));
        const auto original = saved(rack.engine);
        rack.mutateGraph([&] { rack.engine.lanes[0]->slots.clear(); });
        const bool restored = rack.undoLastStructureEdit().isEmpty();
        auto* restoredMatrix = rack.engine.lanes[0]->slots.empty() ? nullptr
            : dynamic_cast<MatrixIrProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get());
        IrAssetCodec::Digest expected{}, actual{};
        check("deleted embedded matrix IR restores exact coefficients metadata and mix", installed && restored && restoredMatrix
            && !original.isEmpty() && saved(rack.engine) == original
            && IrAssetCodec::identity(asset, expected, diagnostic)
            && IrAssetCodec::identity(restoredMatrix->originalAsset(), actual, diagnostic)
            && expected == actual && restoredMatrix->wetMixPercent() == 37.0f);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -6.0f));
        rack.mutateGraph([&] { rack.engine.addLane(); });
        rack.mutateGraph([&] { rack.engine.lanes[0]->slots[0]->processor = std::make_unique<CaptureFailure>(); });
        check("post-edit capture failure cannot claim undo and restores controls", !rack.canUndoStructure()
            && rack.isEnabled() && rack.notice.contains(juce::String::fromUTF8("此步无法撤销")));
        const auto count = rack.engine.lanes.size();
        rack.mutateGraph([&] { rack.engine.addLane(); });
        check("pre-edit capture failure permits repair without stale undo", rack.engine.lanes.size() == count + 1
            && !rack.canUndoStructure() && rack.isEnabled());
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.mutateGraph([] {});
        check("no-op on fresh authoring creates no undo", !rack.canUndoStructure());
        rack.mutateGraph([&] { rack.engine.addLane(); });
        juce::String error, text;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -1.0f));
        rack.engine.lanes[0]->slots[0]->processor = std::make_unique<CaptureFailure>();
        check("capture failure at undo leaves current graph and history intact", rack.undoLastStructureEdit().isNotEmpty()
            && rack.structureUndo != nullptr && rack.isEnabled() && !rack.captureUndoState(text, error));
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        auto node = trim(rack.library, -6.0f);
        auto callback = std::make_unique<CaptureCallback>();
        auto* fixture = callback.get(); node->processor = std::move(callback);
        rack.engine.lanes[0]->slots.push_back(std::move(node));
        rack.mutateGraph([&] { rack.engine.addLane(); });
        const auto laneCount = rack.engine.lanes.size();
        fixture->onCapture = [&rack] { rack.clearStructureUndo(); };
        check("state-capture callback clearing history refuses undo without replacing graph", rack.undoLastStructureEdit().isNotEmpty()
            && !rack.canUndoStructure() && rack.isEnabled() && rack.engine.lanes.size() == laneCount
            && rack.engine.lanes[0]->slots[0]->processor.get() == fixture);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.protection = false;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library, -6.0f));
        const auto id = rack.engine.lanes[0]->slots[0]->instanceId;
        const std::vector<ProcessGraph::RouteConnection> serial{
            {"INPUT",0,id,0,0},{"INPUT",1,id,1,0},{id,0,"OUTPUT",0,0},{id,1,"OUTPUT",1,0}};
        const std::vector<ProcessGraph::RouteConnection> direct{
            {"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}};
        rack.engine.setRoutingConnections(serial); rack.rebuild();
        auto* processor = rack.engine.lanes[0]->slots[0]->processor.get();
        const bool edited = rack.editRouting(direct).isEmpty();
        // The same invalidation used by opening a drawer and moving controls.
        rack.clearStructureUndo(true);
        *dynamic_cast<Builtin*>(processor)->amount = -12.0f;
        rack.engine.master.gainDb = -3.0f;
        rack.engine.lanes[0]->pan = .25f;
        const auto tuned = rack.engine.session();
        check("cable undo survives parameter and fader edits without whole-state capture",
            edited && rack.canUndoStructure() && rack.routingUndo && !rack.structureUndo);
        const bool undone = rack.undoLastStructureEdit().isEmpty();
        auto expected = tuned.clone();
        ProcessGraph expectedGraph; expectedGraph.loadSession(expected, rack.library);
        expectedGraph.setRoutingConnections(serial);
        check("cable undo restores only wires and retains original processor and tuned session",
            undone && rack.engine.routingConnections() == serial
            && rack.engine.lanes[0]->slots[0]->processor.get() == processor
            && saved(rack.engine) == saved(expectedGraph) && !rack.canUndoStructure()
            && rack.canRedoRouting() && rack.undoStructure.isEnabled()
            && rack.undoStructure.getButtonText() == juce::String::fromUTF8("重做接线"));
        ProcessGraph reopened;
        const bool loaded = reopened.loadSession(rack.engine.session(), rack.library).isEmpty();
        check("saved cable undo reopens the restored wires and later tuning",
            loaded && saved(reopened) == saved(rack.engine));
        float input[256], a[256]{}, b[256]{}; std::fill_n(input, 256, .05f);
        const float* inputs[]{input,input}; float* outputsA[]{a,b};
        float c[256]{}, d[256]{}; float* outputsB[]{c,d};
        bool pcm = rack.engine.prepare(48000,256).isEmpty() && reopened.prepare(48000,256).isEmpty();
        for (int block=0; pcm && block<20; ++block)
        {
            rack.engine.process(inputs,2,outputsA,2,256); reopened.process(inputs,2,outputsB,2,256);
            for (int i=0;i<256;++i) pcm &= std::isfinite(a[i]) && a[i]==c[i] && b[i]==d[i];
        }
        check("restored cables render finite PCM identical to saved-and-reopened tuned graph",
            pcm && std::abs(a[255] - .05f * juce::Decibels::decibelsToGain(-15.0f)) < 1.0e-6f);
        rack.engine.release(); reopened.release();
        rack.clearStructureUndo(true);
        *dynamic_cast<Builtin*>(processor)->amount = -9.0f;
        rack.engine.master.gainDb = -5.0f;
        rack.showAuthoringNodes(false); rack.showAuthoringNodes(true);
        ProcessGraph redoExpected; redoExpected.loadSession(rack.engine.session(), rack.library);
        redoExpected.setRoutingConnections(direct);
        const bool redone = rack.keyPressed(juce::KeyPress('Z',
            juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier, 0));
        check("cable redo hotkey restores wires and preserves subsequent tuning and processor identity",
            redone && rack.engine.routingConnections() == direct && saved(rack.engine) == saved(redoExpected)
            && rack.engine.lanes[0]->slots[0]->processor.get() == processor);
        check("successful cable redo returns the shared button to undo",
            rack.canUndoStructure() && !rack.canRedoRouting() && rack.undoStructure.isEnabled()
            && rack.undoStructure.getButtonText() == juce::String::fromUTF8("撤销接线"));
        rack.undoStructure.onClick();
        check("shared cable undo button retains redo after a complete round trip",
            rack.engine.routingConnections() == serial && rack.canRedoRouting() && !rack.canUndoStructure());
        const auto beforeRefusedRedo = saved(rack.engine);
        rack.activityDepth = 1;
        check("busy cable redo retains record and current tuning", rack.redoLastRoutingEdit().isNotEmpty()
            && rack.routingUndo && saved(rack.engine) == beforeRefusedRedo);
        rack.activityDepth = 0; rack.engine.running = true;
        check("running graph refuses cable redo", !rack.canRedoRouting() && rack.redoLastRoutingEdit().isNotEmpty());
        rack.engine.running = false; rack.setEnabled(false);
        check("disabled authoring refuses cable redo", !rack.canRedoRouting() && rack.redoLastRoutingEdit().isNotEmpty());
        rack.setEnabled(true);
        rack.undoStructure.onClick();
        check("shared redo button uses the same preserved routing record",
            rack.engine.routingConnections() == direct && rack.canUndoStructure()
            && rack.engine.lanes[0]->slots[0]->processor.get() == processor);
        rack.undoLastStructureEdit();
        rack.engine.setRoutingConnections(direct); // External change is not overwritten by redo either.
        const auto beforeStaleRedo = saved(rack.engine);
        check("externally changed cables reject stale redo without modifying sound",
            rack.redoLastRoutingEdit().isNotEmpty() && !rack.canRedoRouting()
            && saved(rack.engine) == beforeStaleRedo);
        rack.engine.setRoutingConnections(serial); rack.editRouting(direct); rack.undoLastStructureEdit();
        auto alternate = direct; alternate.pop_back();
        const bool branched = rack.editRouting(alternate).isEmpty();
        check("a new cable edit after undo replaces the redo branch", branched && !rack.canRedoRouting()
            && rack.canUndoStructure() && rack.engine.routingConnections() == alternate);
        rack.undoLastStructureEdit();
        rack.mutateGraph([&] { rack.engine.addLane(); });
        check("a structural edit after cable undo clears cable redo", !rack.canRedoRouting()
            && !rack.routingUndo && rack.structureUndo);
        rack.engine.setRoutingConnections(serial);
        rack.editRouting(direct);
        rack.activityDepth = 1;
        check("busy cable undo rejects without consuming the record",
            rack.undoLastStructureEdit().isNotEmpty() && rack.routingUndo && rack.engine.routingConnections()==direct);
        rack.activityDepth = 0;
        rack.engine.setRoutingConnections(serial); // Out-of-band change is never overwritten.
        const auto retained = saved(rack.engine);
        check("changed cables reject stale undo without modifying the tuned graph",
            rack.undoLastStructureEdit().isNotEmpty() && saved(rack.engine)==retained && !rack.canUndoStructure());
        rack.editRouting(direct);
        rack.engine.lanes[0]->slots[0] = trim(rack.library,-8.0f);
        const auto replacement = saved(rack.engine);
        check("replaced endpoint rejects cable undo without touching replacement",
            rack.undoLastStructureEdit().isNotEmpty() && saved(rack.engine)==replacement);
        rack.engine.setRoutingConnections(direct); rack.rebuild();
        auto removed = direct; removed.pop_back();
        rack.editRouting(removed); rack.mutateGraph([&] { rack.engine.addLane(); });
        check("machine changes replace cable undo with original structural history",
            !rack.routingUndo && rack.structureUndo && rack.canUndoStructure());
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        IrAsset asset; asset.sourceRate=48000; asset.metadata={"Cable undo IR", "synthetic", "test"};
        for (auto& path : asset.matrix) path.resize(17);
        asset.matrix[0][0]=.7f; asset.matrix[3][1]=.55f;
        auto slot=rack.library.builtin("matrix-ir");
        auto* matrix=dynamic_cast<MatrixIrProcessor*>(slot->processor.get()); std::string diagnostic;
        const bool installed=matrix->setOriginalAsset(asset,diagnostic);
        const auto id=slot->instanceId; rack.engine.lanes[0]->slots.push_back(std::move(slot));
        const std::vector<ProcessGraph::RouteConnection> serial{
            {"INPUT",0,id,0,0},{"INPUT",1,id,1,0},{id,0,"OUTPUT",0,0},{id,1,"OUTPUT",1,0}};
        const std::vector<ProcessGraph::RouteConnection> direct{
            {"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}};
        rack.engine.setRoutingConnections(serial); rack.rebuild(); rack.editRouting(direct);
        const bool tuned=matrix->setParameterPlain("mix",37.0f);
        juce::MemoryBlock before,after; matrix->getStateInformation(before);
        const bool undone=rack.undoLastStructureEdit().isEmpty(); matrix->getStateInformation(after);
        check("IR Mix37 and full opaque state survive cable undo on the same processor",
            installed && tuned && undone && matrix==rack.engine.lanes[0]->slots[0]->processor.get()
            && before==after && matrix->wetMixPercent()==37.0f && rack.engine.routingConnections()==serial);
        const bool redone = rack.redoLastRoutingEdit().isEmpty(); matrix->getStateInformation(after);
        check("IR Mix37 opaque state survives cable redo without processor replacement", redone
            && before == after && matrix == rack.engine.lanes[0]->slots[0]->processor.get()
            && matrix->wetMixPercent() == 37.0f && rack.engine.routingConnections() == direct);
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance;
        rack.engine.protection=false;
        rack.engine.lanes[0]->slots.push_back(trim(rack.library,-6.0f));
        rack.engine.restoreAutomaticRouting(); rack.engine.addLane();
        rack.engine.lanes[1]->slots.push_back(trim(rack.library,-50.0f));
        rack.engine.setLaneOutputConnected(1,false); rack.rebuild();
        const auto automatic=rack.engine.routingConnections();
        auto* processor=rack.engine.lanes[0]->slots[0]->processor.get();
        const std::vector<ProcessGraph::RouteConnection> direct{
            {"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}};
        const bool edited=rack.editRouting(direct).isEmpty();
        rack.clearStructureUndo(true);
        *dynamic_cast<Builtin*>(processor)->amount=-12.0f;
        rack.engine.lanes[0]->gainDb=-4.0f; rack.engine.master.gainDb=-3.0f;
        ProcessGraph expected;
        expected.loadSession(rack.engine.session(),rack.library); expected.restoreAutomaticRouting(false);
        const bool undone=rack.undoLastStructureEdit().isEmpty();
        check("first legacy cable edit retains later tuning and returns to exact automatic topology",
            edited && undone && !rack.engine.hasExplicitRouting() && rack.engine.routingConnections()==automatic
            && rack.engine.lanes[0]->slots[0]->processor.get()==processor && saved(rack.engine)==saved(expected));
        check("automatic cable undo retains disconnected branch and schema2 mode",
            !rack.engine.lanes[1]->outputConnected && int(rack.engine.session()["schema"])==2
            && rack.engine.session()["routing"].isVoid());
        ProcessGraph reopened;
        const bool loaded=reopened.loadSession(rack.engine.session(),rack.library).isEmpty();
        check("first cable undo saves and reopens automatic mode and later tuning",
            loaded && !reopened.hasExplicitRouting() && saved(reopened)==saved(rack.engine));
        const bool redone = rack.redoLastRoutingEdit().isEmpty();
        check("legacy automatic cable undo can redo the explicit edit without reconnecting parked branch",
            redone && rack.engine.hasExplicitRouting() && rack.engine.routingConnections() == direct
            && !rack.engine.lanes[1]->outputConnected && rack.engine.lanes[0]->slots[0]->processor.get() == processor);
        const bool undoneAgain = rack.undoLastStructureEdit().isEmpty();
        check("redo then undo restores exact automatic mode and subsequent tuning",
            undoneAgain && !rack.engine.hasExplicitRouting() && rack.engine.routingConnections() == automatic
            && saved(rack.engine) == saved(expected) && rack.canRedoRouting());
        float input[256],a[256]{},b[256]{},c[256]{},d[256]{}; std::fill_n(input,256,.05f);
        const float* inputs[]{input,input}; float* outputsA[]{a,b}; float* outputsB[]{c,d};
        bool pcm=rack.engine.prepare(48000,256).isEmpty() && reopened.prepare(48000,256).isEmpty();
        for(int block=0;pcm&&block<20;++block)
        {
            rack.engine.process(inputs,2,outputsA,2,256); reopened.process(inputs,2,outputsB,2,256);
            for(int i=0;i<256;++i) pcm &= std::isfinite(a[i]) && a[i]==c[i] && b[i]==d[i];
        }
        check("first cable undo renders actual tuned automatic PCM without reconnecting parked branch",
            pcm && std::abs(a[255]-.05f*juce::Decibels::decibelsToGain(-19.0f))<1.0e-6f);
        rack.engine.release(); reopened.release();
        const bool recabled=rack.editRouting(direct).isEmpty();
        // Public branch switches correctly refuse schema3 edits. Simulate an
        // out-of-band write instead to exercise the defensive identity guard.
        rack.engine.lanes[1]->outputConnected.store(true);
        const auto retained=saved(rack.engine);
        check("legacy branch switch drift rejects cable undo without clobbering current settings",
            recabled && rack.undoLastStructureEdit().isNotEmpty() && saved(rack.engine)==retained && !rack.canUndoStructure());
    }
    {
        SignalCabinet cabinet; cabinet.setSize(1440,940);
        const std::array<juce::String,5> ids{"INPUT","SPECTRAL","CHANNEL","MIX","OUTPUT"};
        std::vector<SignalCabinet::Endpoint> machines;
        std::vector<MonoPatchPanel::Cable> cables;
        for (size_t i=0;i<ids.size();++i)
        {
            SignalCabinet::Endpoint e; e.id=ids[i]; e.name=ids[i]; e.confirmed=true;
            e.kind=i==0?PatchGraph::Kind::source:i==4?PatchGraph::Kind::sink:
                i==1?PatchGraph::Kind::processor:PatchGraph::Kind::mixer;
            e.inputPorts=i==0?0:i==3?8:1; machines.push_back(e);
            if(i) for(int ch=0;ch<2;++ch) cables.push_back({ids[i-1],ids[i],ch,ch,0});
        }
        int positionCalls=0; cabinet.actions.position=[&](auto,auto){++positionCalls;};
        cabinet.configure(machines,cables,true,true);
        std::map<juce::String,juce::Point<int>> before;
        for(const auto& id:ids) before[id]=cabinet.position(id);
        cabinet.frameFirstView();
        check("provisional large authoring surface retains full-size machines before embedding",!cabinet.isNodeOverview());
        cabinet.setSize(1228,480); bool unchanged=true;
        for(const auto& id:ids) unchanged &= cabinet.position(id)==before[id];
        check("first cabinet framing reveals a small complete chain without moving machines or cables",framedWiredCabinet(cabinet)&&unchanged
            && cabinet.nodeViewScale()<1&&positionCalls==0&&cabinet.patchPanel.connections()==cables);
        cabinet.revealControl(cabinet.card("INPUT")->gain,false);
        check("programmatic focus retains the overview camera",cabinet.isNodeOverview()&&cabinet.nodeViewScale()<1);
        cabinet.select("MIX");cabinet.setNodeOverview(false);
        check("near view brings the selected lower machine into the viewport",cabinet.nodeVisibleWorldBounds().contains(cabinet.card("MIX")->getBounds().toFloat())
            && cabinet.nodeCameraPosition().y>0&&positionCalls==0);
        cabinet.configure(machines,cables,true,true);cabinet.frameFirstView();
        check("telemetry refresh and repeated first-view request preserve explicit near view",!cabinet.isNodeOverview()&&cabinet.nodeViewScale()==1);
        SignalCabinet large;large.setSize(1228,480);machines[1].positioned=true;machines[1].position={8000,8000};
        large.configure(machines,cables,true,true);large.frameFirstView();
        check("first framing keeps a large authored cabinet readable instead of shrinking without fitting",!large.isNodeOverview()
            &&large.nodeViewScale()==1&&large.position("SPECTRAL")==juce::Point<int>(8000,8000));
        SignalCabinet compactCabinet;compactCabinet.setSize(1228,480);
        compactCabinet.configure({machines.front(),machines.back()},{{"INPUT","OUTPUT",0,0,0},{"INPUT","OUTPUT",1,1,0}},true,true);compactCabinet.frameFirstView();
        check("a two-interface cabinet keeps its original full-size front panels",!compactCabinet.isNodeOverview()&&compactCabinet.nodeViewScale()==1);
    }
    {
        SignalCabinet cabinet; cabinet.setSize(1228,538);
        const std::array<juce::String,6> ids{"INPUT","IR","CHANNEL","MIX","LIMIT","OUTPUT"};
        std::vector<SignalCabinet::Endpoint> machines;
        for(size_t i=0;i<ids.size();++i)
        {
            SignalCabinet::Endpoint e; e.id=ids[i]; e.name=ids[i]; e.confirmed=true;
            e.kind=i==0?PatchGraph::Kind::source:i==5?PatchGraph::Kind::sink:
                (i==2||i==3)?PatchGraph::Kind::mixer:PatchGraph::Kind::processor;
            e.inputPorts=i==0?0:(i==2||i==3)?8:1; e.editable=i==1;
            e.gainAvailable=i==0||i==5;
            e.lane=(i==1||i==2)?0:(i==4||i==5)?-1:-2; e.slot=(i==1||i==4)?0:-1;
            machines.push_back(e);
        }
        std::vector<MonoPatchPanel::Cable> cables;
        for(size_t i=1;i<ids.size();++i) for(int channel=0;channel<2;++channel)
            cables.push_back({ids[i-1],ids[i],channel,channel,0});
        cabinet.configure(machines,cables,true,true);
        const auto inputBounds=cabinet.card("INPUT")->getBounds(), outputBounds=cabinet.card("OUTPUT")->getBounds();
        const std::array<juce::Point<int>,4> places{{{36,300},{386,300},{736,300},{36,585}}};
        for(size_t i=0;i<places.size();++i) cabinet.move(ids[i+1],places[i],false);
        int positionCalls=0,editCalls=0; cabinet.actions.position=[&](auto,auto){++positionCalls;};
        juce::String edited;
        cabinet.actions.edit=[&](const auto& id){++editCalls; edited=id;};
        cabinet.setMixerView(true,false);
        std::map<juce::String,juce::Rectangle<int>> deskBefore;
        for(const auto& card:cabinet.cards) if(card->isVisible()) deskBefore[card->state.id]=card->getBounds();
        cabinet.setMixerView(false,false);
        auto* original=cabinet.card("IR");
        cabinet.setNodeOverview(true);
        bool samePositions=true;
        for(size_t i=0;i<places.size();++i) samePositions &= cabinet.position(ids[i+1])==places[i];
        const auto fixedEnds=[&] { return cabinet.card("INPUT")->getBounds()==inputBounds && cabinet.card("OUTPUT")->getBounds()==outputBounds; };
        check("four machines fit between fixed input and output without altering positions or cables",
            framedWiredCabinet(cabinet) && fixedEnds() && samePositions && positionCalls==0
            && cabinet.patchPanel.connections()==cables && cabinet.card("IR")==original);
        bool inverse=true;
        for(const auto& socket:cabinet.patchPanel.ports())
        {
            const auto screen=cabinet.viewport.getLocalPoint(&cabinet.patchPanel,socket.point);
            const auto local=cabinet.patchPanel.getLocalPoint(&cabinet.viewport,screen);
            inverse &= local.getDistanceFrom(socket.point)<.001f;
        }
        check("scaled socket screen positions roundtrip through actual JUCE inverse transform",inverse);
        // The patch panel now projects jacks into screen pixels, independently of chassis zoom.
        const auto& ports=cabinet.patchPanel.ports();
        const auto jack=std::find_if(ports.begin(),ports.end(),[](const auto& p)
            { return p.machine=="IR" && p.output && p.channel==0 && p.visible && p.presented; });
        const auto pickup=jack==ports.end()?juce::Point<int>{}
            :juce::Point<int>{juce::roundToInt(jack->point.x),juce::roundToInt(jack->point.y)};
        check("a projected machine jack picks up at thirteen screen pixels and rejects fifteen",
            jack!=ports.end() && cabinet.patchPanel.hitTest(pickup.x-13,pickup.y)
            && !cabinet.patchPanel.hitTest(pickup.x-15,pickup.y));
        const auto scale=cabinet.nodeViewScale(); cabinet.beginMove("IR",{36,300}); cabinet.updateMove({136,350});
        check("overview card drag keeps camera fixed and uses workspace deltas",
            cabinet.nodeViewScale()==scale && cabinet.position("IR")==juce::Point<int>(136,350));
        cabinet.endMove({136,350});
        check("overview drag publishes one real position change",positionCalls==1);
        // Moving a chassis leaves automatic framing and keeps the exact zoom and pan.
        const auto dragPan=cabinet.nodeCameraPosition();
        cabinet.setMixerView(true,false);
        bool sameDesk=true;
        for(const auto& item:deskBefore) sameDesk &= cabinet.card(item.first)->isVisible() && cabinet.card(item.first)->getBounds()==item.second;
        check("MIXER always uses original unscaled hardware geometry",sameDesk && cabinet.workspace.getTransform().isIdentity() && cabinet.nodeViewScale()==1.0f);
        cabinet.setMixerView(false,false);
        check("returning NODE restores camera without another position or wiring change",
            !cabinet.isNodeOverview() && cabinet.nodeViewScale()==scale && cabinet.nodeCameraPosition()==dragPan && fixedEnds()
            && cabinet.position("IR")==juce::Point<int>(136,350) && positionCalls==1 && cabinet.patchPanel.connections()==cables);
        cabinet.setNodeOverview(true);
        const auto overviewPan=cabinet.nodeCameraPosition();
        const auto overviewScale=cabinet.nodeViewScale();
        const auto sameOverview=[&] { return cabinet.isNodeOverview() && cabinet.nodeViewScale()==overviewScale
            && cabinet.nodeCameraPosition()==overviewPan && fixedEnds() && positionCalls==1 && cabinet.patchPanel.connections()==cables; };
        const bool opened=cabinet.card("IR")->activateEdit();
        check("opening the IR editor preserves the overview for drawer capture",
            opened && editCalls==1 && edited=="IR" && cabinet.selection()=="IR" && sameOverview());
        const auto inputGain=cabinet.card("INPUT")->gain.getValue(), outputGain=cabinet.card("OUTPUT")->gain.getValue();
        const bool focusedInput=cabinet.card("INPUT")->activateEdit();
        check("fixed input activates without replacing the overview or editing its gain",
            focusedInput && cabinet.selection()=="INPUT" && editCalls==1 && sameOverview()
            && cabinet.card("INPUT")->gain.getValue()==inputGain);
        const bool focusedOutput=cabinet.cardKey("OUTPUT",juce::KeyPress(juce::KeyPress::returnKey));
        check("keyboard activation selects fixed output without changing gain, camera or wiring",
            focusedOutput && cabinet.selection()=="OUTPUT" && editCalls==1 && sameOverview()
            && cabinet.card("OUTPUT")->gain.getValue()==outputGain);
        cabinet.setNodeOverview(true);
        check("unknown focus target cannot change explicit overview camera", !cabinet.focusCard("absent") && cabinet.isNodeOverview());
        std::map<juce::String,juce::Point<int>> beforeArrange;
        for(const auto& id:ids) beforeArrange[id]=cabinet.position(id);
        cabinet.setNodeOverview(true); const auto beforeScale=cabinet.nodeViewScale();
        const bool arranged=cabinet.arrangeMachines(); bool clearFaces=true;
        for(size_t i=1;i+1<ids.size();++i)
        {
            const auto* face=cabinet.card(ids[i]);
            for(size_t j=i+1;j+1<ids.size();++j) clearFaces &= !face->getBounds().expanded(12).intersects(cabinet.card(ids[j])->getBounds());
        }
        check("explicit arrangement enlarges the four movable faces without clipping, overlap or recabling",arranged
            && cabinet.nodeViewScale()>beforeScale && framedWiredCabinet(cabinet) && clearFaces
            && cabinet.patchPanel.connections()==cables && cabinet.card("IR")==original);
        check("arrangement keeps INPUT and OUTPUT on their original sides outside the machine bay",
            fixedEnds() && inputBounds.getRight()<=cabinet.viewport.getX() && outputBounds.getX()>=cabinet.viewport.getRight()
            && inputBounds.getY()==outputBounds.getY());
        const bool restored=cabinet.arrangeMachines(); bool sameArrangement=true;
        for(const auto& item:beforeArrange) sameArrangement &= cabinet.position(item.first)==item.second;
        check("second arrange restores every authored machine position and original overview",restored && sameArrangement
            && cabinet.nodeViewScale()==beforeScale && cabinet.nodeCameraPosition()==overviewPan && fixedEnds()
            && cabinet.patchPanel.connections()==cables);
        cabinet.move("LIMIT",{8000,8000},false); cabinet.setNodeOverview(true);
        const bool wholePatch=framedWiredCabinet(cabinet) && cabinet.tinyNodeOverview() && fixedEnds();
        check("large patch fits in View All and its distant limiter remains reachable at working size",
            wholePatch && cabinet.focusCard("LIMIT") && cabinet.nodeViewScale()==1.f && !cabinet.isNodeOverview()
            && cabinet.nodeVisibleWorldBounds().contains(cabinet.card("LIMIT")->getBounds().toFloat())
            && cabinet.position("LIMIT")==juce::Point<int>(8000,8000) && fixedEnds() && cabinet.patchPanel.connections()==cables);
    }
    {
        MonoPatchPanel panel;
        panel.setSize(600,300);
        panel.configure({{"IN","Input",true,0,0,{100,100},true}, {"OUT","Output",false,0,0,{400,100},true}},{});
        panel.setViewScale(.5f);
        check("overview jack retains thirteen-pixel screen pickup range", panel.hitTest(74,100) && !panel.hitTest(71,100));
        int changes=0; panel.onChange=[&](const auto& candidate){++changes; panel.configure(panel.ports(),candidate);};
        panel.begin(0); panel.drag({438,100}); panel.finish({438,100});
        const bool delivered=dispatchPostedAction();
        check("overview nineteen-pixel screen drop connects actual cable", delivered && changes==1 && panel.connections().size()==1
            && panel.connections()[0].source=="IN" && panel.connections()[0].destination=="OUT");
        panel.configure({{"IN","Input",true,0,0,{100,100},true}, {"OUT","Output",false,0,0,{400,100},true}},{});
        panel.begin(0); panel.drag({442,100}); panel.finish({442,100});
        check("overview rejects drop outside original screen radius", changes==1 && panel.connections().empty());
        panel.setViewScale(1.f);
        check("original-size jack pickup range remains unchanged", panel.hitTest(87,100) && !panel.hitTest(85,100));
        panel.setViewScale(.5f);
        panel.configure({{"IN","Input",true,0,0,{100,100},true,{95,95,10,10}}},{});
        check("explicit breakout cells never expand under camera compensation", panel.hitTest(100,100) && !panel.hitTest(106,100));
        panel.configure({{"IN","Input",true,0,0,{100,100},true}, {"OUT","Output",false,0,0,{400,100},true}},{{"IN","OUT",0,0,0}});
        const auto now=juce::Time::getCurrentTime();
        const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(),{426,100},juce::ModifierKeys::leftButtonModifier,
            1.f,0.f,0.f,0.f,0.f,&panel,&panel,now,{426,100},now,1,false);
        panel.mouseDown(click); panel.finish({426,100});
        const bool clickDone=dispatchPostedAction();
        check("off-centre seated plug click never requests a wire change", clickDone && changes==1
            && panel.connections().size()==1 && !panel.animationTimerRunning());
        panel.mouseDown(click); panel.finish({440,100});
        const bool jitterDone=dispatchPostedAction();
        check("seven screen pixels from actual pickup do not unplug", jitterDone && changes==1 && panel.connections().size()==1);
        panel.mouseDown(click); panel.finish({444,100});
        const bool unplugDone=dispatchPostedAction();
        check("nine screen pixels beyond actual pickup can deliberately unplug", unplugDone && changes==2 && panel.connections().empty());
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance; rack.setSize(1040,720);
        auto slot=rack.library.builtin("harmonic-color-4x");
        auto* colour=dynamic_cast<ColorProcessor*>(slot->processor.get());
        const bool tuned=colour && colour->setParameterPlain("drive",9.5f) && colour->setParameterPlain("bias",.17f)
            && colour->setParameterPlain("mix",.63f) && colour->setParameterPlain("trim",-2.2f);
        std::array<float,4> values{};
        if(colour) for(size_t i=0;i<values.size();++i) values[i]=colour->getParameters()[int(i)]->getValue();
        const auto id=slot->instanceId; rack.engine.lanes[0]->slots.push_back(std::move(slot));
        check("colour quality fixture connects the machine to its actual processing path",rack.engine.restoreAutomaticRouting().isEmpty());
        rack.rebuild();
        const auto wires=rack.engine.routingConnections();
        rack.editSlot(0,0);
        auto* editor=dynamic_cast<BuiltinEditor*>(rack.engine.lanes[0]->slots[0]->processor->getActiveEditor());
        auto* selector=editor?dynamic_cast<juce::ComboBox*>(editor->findChildWithID("colour-quality")):nullptr;
        check("stopped colour machine exposes its confirmed quality selector",tuned && selector && selector->isEnabled() && selector->getSelectedId()==4);
        if(selector) selector->setSelectedId(8,juce::sendNotificationSync);
        const bool delivered=dispatchPostedAction();
        auto* changed=dynamic_cast<ColorProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get());
        bool exact=changed!=nullptr;
        if(changed) for(size_t i=0;i<values.size();++i) exact &= changed->getParameters()[int(i)]->getValue()==values[i];
        auto* reopened=changed?dynamic_cast<BuiltinEditor*>(changed->getActiveEditor()):nullptr;
        auto* confirmed=reopened?dynamic_cast<juce::ComboBox*>(reopened->findChildWithID("colour-quality")):nullptr;
        check("panel quality switch recreates and reopens eight-times machine retaining all four targets and original wiring",
            delivered && changed && changed->oversamplingFactor()==8 && exact && rack.engine.lanes[0]->slots[0]->instanceId==id
            && rack.engine.routingConnections()==wires && confirmed && confirmed->getSelectedId()==8);
        if(confirmed) confirmed->setSelectedId(4,juce::sendNotificationSync);
        rack.closeEditors(); rack.editSlot(0,0);
        const bool staleDelivered=dispatchPostedAction();
        check("closed colour panel cannot switch a subsequently reopened machine",staleDelivered
            && rack.engine.lanes[0]->slots[0]->processor.get()==changed && changed && changed->oversamplingFactor()==8);
        rack.closeEditors();
        const auto prepared=rack.engine.prepare(48000,256);
        check("changed quality is used by actual offline graph preparation / " + prepared
            + " / internal=" + juce::String(rack.engine.internalGraphLatencySamples())
            + " / processor=" + juce::String(changed?changed->getLatencySamples():-1),changed && prepared.isEmpty()
            && changed->isPrepared() && rack.engine.internalGraphLatencySamples()>=changed->getLatencySamples() && changed->getLatencySamples()>0);
        rack.engine.stop();
        if(changed) changed->setParameterPlain("drive",12.75f);
        rack.editSlot(0,0);
        auto* returnEditor=dynamic_cast<BuiltinEditor*>(rack.engine.lanes[0]->slots[0]->processor->getActiveEditor());
        auto* returnSelector=returnEditor?dynamic_cast<juce::ComboBox*>(returnEditor->findChildWithID("colour-quality")):nullptr;
        if(returnSelector) returnSelector->setSelectedId(4,juce::sendNotificationSync);
        const bool returned=dispatchPostedAction();
        auto* restored=dynamic_cast<ColorProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get());
        auto* drive=restored?dynamic_cast<juce::AudioParameterFloat*>(restored->getParameters()[0]):nullptr;
        check("quality can switch back while retaining subsequent tuning rather than an old structural snapshot",returned
            && restored && restored->oversamplingFactor()==4 && drive && drive->get()==12.75f
            && rack.engine.lanes[0]->slots[0]->instanceId==id && rack.engine.routingConnections()==wires);
        rack.closeEditors();
        ColorProcessor liveColour(4); BuiltinEditor readOnly(liveColour);
        auto* fixed=dynamic_cast<juce::ComboBox*>(readOnly.findChildWithID("colour-quality"));
        check("ownerless live colour panel shows quality without a structural mutation control",fixed && !fixed->isEnabled() && fixed->getSelectedId()==4);
        rack.engine.master.gainDb=-30;
        colourQualityFixture=rack.engine.session();
    }
    {
        // The stopped editor is destroyed by each real quality change. Always
        // address controls on the replacement machine after the posted action.
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance; rack.setSize(1040, 720);
        auto slot = rack.library.builtin("harmonic-color-4x");
        const auto id = slot->instanceId;
        rack.engine.lanes[0]->slots.push_back(std::move(slot));
        const bool routed = rack.engine.restoreAutomaticRouting().isEmpty();
        rack.rebuild();
        const auto wiring = rack.engine.routingConnections();
        const auto current = [&] { return dynamic_cast<ColorProcessor*>(rack.engine.lanes[0]->slots[0]->processor.get()); };
        const auto button = [&](const char* name) -> juce::TextButton*
        {
            auto* panel = current() ? current()->getActiveEditor() : nullptr;
            return panel ? dynamic_cast<juce::TextButton*>(panel->findChildWithID(name)) : nullptr;
        };
        const auto click = [&](const char* name)
        {
            auto* key = button(name);
            if (!key || !key->isEnabled() || !key->onClick) return false;
            key->onClick(); return true;
        };
        const auto change = [&](int factor)
        {
            auto* panel = current() ? current()->getActiveEditor() : nullptr;
            auto* selector = panel ? dynamic_cast<juce::ComboBox*>(panel->findChildWithID("colour-quality")) : nullptr;
            if (!selector || !selector->isEnabled()) return false;
            selector->setSelectedId(factor, juce::sendNotificationSync);
            return dispatchPostedAction() && current() && current()->oversamplingFactor() == factor
                && current()->getActiveEditor() && rack.engine.lanes[0]->slots[0]->instanceId == id
                && rack.engine.routingConnections() == wiring;
        };
        const auto targets = [&]
        {
            std::array<float, 4> values{};
            if (auto* p = current())
                for (int n = 0; n < 4; ++n) values[size_t(n)] = p->getParameters()[n]->getValue();
            return values;
        };
        const bool a = current() && current()->setParameterPlain("drive", 3.f) && current()->setParameterPlain("mix", .27f);
        const auto toneA = targets();
        rack.editSlot(0, 0);
        const bool b = click("colourToneB") && current()->setParameterPlain("drive", 11.f)
            && current()->setParameterPlain("bias", -.2f) && current()->setParameterPlain("mix", .71f)
            && current()->setParameterPlain("trim", -3.f);
        const auto toneB = targets();
        // Reopen to refresh the button state without depending on a timer tick.
        rack.closeEditors(); rack.editSlot(0, 0);
        const bool dry = click("colourDry");
        const auto dryB = targets();
        const bool copied = click("colourToneCopy");
        const bool switched = change(8);
        check("4x to 8x reopens the same dry B without restoring wet audio",
            routed && a && b && dry && copied && dryB[2] == 0 && switched && current()->toneComparisonSelection() == 1
            && targets() == dryB && button("colourToneB") && button("colourToneB")->getToggleState());
        const bool undo = button("colourToneCopy") && button("colourToneCopy")->getButtonText() == juce::String::fromUTF8("撤销复制")
            && click("colourToneCopy") && targets() == dryB;
        check("quality change preserves copy undo without reviving an obsolete level match",
            undo && current()->levelMatchState() != ColorProcessor::MatchState::completed);
        check("return after quality replacement restores the exact earlier Mix on B",
            click("colourReturn") && targets() == toneB);
        check("undo after changing oversampling restores the overwritten A",
            click("colourToneA") && targets() == toneA);
        const bool back = change(4);
        check("8x to 4x retains both complete tones and the original wiring",
            back && targets() == toneA && click("colourToneB") && targets() == toneB);
        const bool manual = click("colourDry") && current()->setParameterPlain("mix", .2f)
            && current()->setParameterPlain("mix", 0);
        check("manual Mix edits before quality replacement cannot resurrect a cancelled return",
            manual && change(8) && targets() == dryB && button("colourReturn") && !button("colourReturn")->isEnabled());
        rack.closeEditors();
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance; rack.setSize(1040, 720);
        auto original = trim(rack.library, -4.5f);
        auto* const originalProcessor = original->processor.get();
        const auto originalId = original->instanceId;
        rack.engine.lanes[0]->slots.push_back(std::move(original));
        rack.engine.master.gainDb = -30; rack.engine.protection = false;
        check("existing EQ insertion fixture connects its tuned original machine", rack.engine.restoreAutomaticRouting().isEmpty());
        rack.rebuild();
        const auto before = saved(rack.engine);
        const auto revision = rack.graphRevision;
        const auto inserted = rack.adoptEqText("OUTPUT", revision,
            "Preamp: -3 dB\nFilter 1: ON PK Fc 1200 Hz Gain -2 dB Q 1.2\n", "Headphone correction");
        check("EQ text can be inserted into an existing stopped cabinet without recreating its original machine",
            inserted.isEmpty() && rack.engine.lanes.size() == 2
            && rack.engine.lanes[0]->slots[0]->processor.get() == originalProcessor
            && rack.engine.lanes[0]->slots[0]->instanceId == originalId
            && rack.engine.master.gainDb == -30 && !rack.engine.protection && rack.canUndoStructure());
        const auto adopted = saved(rack.engine);
        const auto invalid = rack.adoptEqText("OUTPUT", rack.graphRevision, "Include: unsupported.txt", "Bad EQ");
        check("rejected EQ text preserves the adopted document and its previous undo",
            invalid.isNotEmpty() && saved(rack.engine) == adopted && rack.canUndoStructure());
        const auto stale = rack.adoptEqText("OUTPUT", revision, "Preamp: -6 dB", "Stale selection");
        check("a stale EQ file selection cannot mutate the current cabinet", stale.isNotEmpty() && saved(rack.engine) == adopted);
        rack.eqImportPending = true;
        check("pending EQ chooser blocks cabinet save and structural edits",
            rack.authoringBusy() && rack.adoptEqText("OUTPUT", rack.graphRevision, "Preamp: -6 dB", "Busy").isNotEmpty()
            && saved(rack.engine) == adopted && !rack.canUndoStructure());
        rack.eqImportPending = false;
        check("ordinary cabinet undo restores the pre-import machines, cables and tuning",
            rack.undoLastStructureEdit().isEmpty() && saved(rack.engine) == before);
        // The command belongs to the current insertion point, not the general
        // disconnected-machine library; preserve it after importing a plugin.
        rack.showMachinePicker("Insertion", true, [](MachinePicker::Choice) {}, true);
        auto selectEq = [&]
        {
            if (!rack.machinePicker) return false;
            rack.machinePicker->search.setText(juce::String::fromUTF8("文本 EQ"), false);
            rack.machinePicker->search.onTextChange();
            juce::Array<juce::var> matches;
            for (int row = 0; row < rack.machinePicker->getNumRows(); ++row)
            {
                rack.machinePicker->list.selectRow(row);
                if (const auto* choice = rack.machinePicker->selectedChoice()) matches.add(choice->builtin);
            }
            eqPickerSearches.add(juce::var(matches));
            // Search also matches purpose text (including "no text needed").
            // Qualify each user action rather than counting a broad EQ query.
            auto find = [&](const juce::String& query, const juce::String& identity)
            {
                rack.machinePicker->search.setText(query, false);
                rack.machinePicker->search.onTextChange();
                const auto* choice = rack.machinePicker->selectedChoice();
                return rack.machinePicker->getNumRows() == 1 && choice && choice->builtin == identity;
            };
            const bool file = find(juce::String::fromUTF8("文本 导入"), "__eqtext__");
            const bool paste = find(juce::String::fromUTF8("粘贴"), "__eqpaste__");
            return file && paste;
        };
        check("insert picker exposes separately searchable EQ file and paste commands", selectEq());
        rack.rememberMachinePickerImport("Insertion", true, [](MachinePicker::Choice) {}, true);
        rack.machinePicker.reset(); rack.returnAfterPluginImport();
        check("return from plugin import preserves EQ file and paste commands and search", dispatchPostedAction()
            && rack.machinePicker && rack.machinePicker->search.getText() == juce::String::fromUTF8("粘贴") && selectEq());
        rack.machinePicker.reset();
        rack.showMachinePicker("Disconnected machine", true, [](MachinePicker::Choice) {});
        check("unconnected-machine picker does not offer an EQ chain without an insertion point", !selectEq());
        rack.machinePicker.reset();
    }
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance; rack.stopTimer(); rack.setSize(1040, 720);
        rack.engine.addLane();
        auto shared = trim(rack.library, -1), leftFirst = trim(rack.library, -2), leftLast = trim(rack.library, -3), right = trim(rack.library, -4);
        const auto sharedId = shared->instanceId, firstId = leftFirst->instanceId, lastId = leftLast->instanceId, rightId = right->instanceId;
        auto* const firstProcessor = leftFirst->processor.get();
        const auto leftId = rack.engine.lanes[0]->instanceId, rightLaneId = rack.engine.lanes[1]->instanceId;
        rack.engine.lanes[0]->name = "LEFT"; rack.engine.lanes[1]->name = "RIGHT";
        rack.engine.lanes[0]->slots.push_back(std::move(shared));
        rack.engine.lanes[0]->slots.push_back(std::move(leftFirst));
        rack.engine.lanes[0]->slots.push_back(std::move(leftLast));
        rack.engine.lanes[1]->slots.push_back(std::move(right));
        const std::vector<ProcessGraph::RouteConnection> routes{
            {"INPUT",0,sharedId,0,0},{"INPUT",1,sharedId,1,0},
            {sharedId,0,firstId,0,0},{firstId,0,lastId,0,0},{lastId,0,leftId,0,3},
            {sharedId,1,rightId,1,0},{rightId,1,rightLaneId,1,5},
            {leftId,0,"OUTPUT",0,0},{rightLaneId,1,"OUTPUT",1,0}};
        check("mono mixer fixture uses actual split stereo source and independent nonzero-port L R paths",
            rack.engine.setRoutingConnections(routes).isEmpty());
        rack.rebuild(); rack.showAuthoringNodes(false);
        auto* cabinet = findCabinet(rack);
        check("mono mixer cabinet is available", cabinet != nullptr);
        if (cabinet)
        {
            const auto& desk = cabinet->deskProjection();
            const auto* leftStrip = desk.strip(leftId); const auto* rightStrip = desk.strip(rightLaneId);
            check("left and right mono INSERT racks list real machines in cable order and retain active-side MAIN assignments",
                leftStrip && rightStrip && leftStrip->channels == 1 && rightStrip->channels == 2
                && leftStrip->main && rightStrip->main && leftStrip->inserts == std::vector<juce::String>{firstId,lastId}
                && rightStrip->inserts == std::vector<juce::String>{rightId});
            check("shared upstream stereo processor belongs to PATCH and is not claimed by either mono insert chain",
                std::find(desk.external.begin(), desk.external.end(), sharedId) != desk.external.end()
                && desk.output.inserts.empty());
            const auto model = cabinet->endpoints();
            const auto cables = cabinet->deskPatchPanel.connections();
            auto stereo = cables;
            stereo.push_back({sharedId,firstId,1,1,0}); stereo.push_back({firstId,lastId,1,1,0}); stereo.push_back({lastId,leftId,1,1,3});
            const auto stereoDesk = DeskProjection::derive(model, stereo);
            check("existing stereo INSERT projection retains ordered full-pair ownership",
                stereoDesk.strip(leftId)->channels == 3 && stereoDesk.strip(leftId)->inserts == std::vector<juce::String>{firstId,lastId});
            auto crossed = cables;
            for (auto& edge : crossed) if (edge.destination == lastId) edge.sourceChannel = 1;
            check("cross-channel wiring is not disguised as a mono INSERT", DeskProjection::derive(model,crossed).strip(leftId)->inserts.empty());
            auto mixed = cables; mixed.push_back({"INPUT",lastId,1,1,0});
            check("extra mixed channel is not folded into a partially used mono INSERT", DeskProjection::derive(model,mixed).strip(leftId)->inserts.empty());
            auto multiPort = cables; multiPort.push_back({"INPUT",leftId,0,0,4});
            check("multiple mixer input ports do not create a false exclusive chain", DeskProjection::derive(model,multiPort).strip(leftId)->inserts.empty());
            auto sendModel = model;
            for (auto& endpoint : sendModel) if (endpoint.id == lastId) endpoint.sendLevel = true;
            check("a SEND remains outside the INSERT rack", DeskProjection::derive(sendModel,cables).strip(leftId)->inserts.empty());
            cabinet->select(leftId);
            auto* card = cabinet->card(firstId);
            check("mono insert exposes name, bypass and menu while the folded rack guards structural changes",
                card && card->isVisible() && card->face == SignalCabinet::Card::Face::insert
                && card->nameplate.isVisible() && card->nameplate.singleClickAvailable()
                && card->bypass.isVisible() && card->bypass.isEnabled() && card->more.isVisible()
                && !card->nameplate.getBounds().intersects(card->bypass.getBounds())
                && !card->more.getBounds().intersects(card->bypass.getBounds())
                && cabinet->guidedRouteNeedsReview() && cabinet->canToggleRackWiring());
            const auto beforeView = saved(rack.engine);
            cabinet->setMixerView(false, false); cabinet->setMixerView(true, false);
            cabinet->revealEndpoint(sharedId); // Uses the existing PATCH rack.
            check("NODE MIXER and shared PATCH navigation do not change any sound document fields",
                cabinet->isMixerView() && saved(rack.engine) == beforeView && cabinet->card(sharedId)->isVisible());
            cabinet->select(leftId);
            auto* opening = cabinet->card(firstId);
            const bool opened = opening && opening->isVisible() && opening->nameplate.isVisible()
                && opening->nameplate.singleClickAvailable() && opening->nameplate.activated();
            check("mono INSERT opens the actual machine while preserving the sound graph",
                opened && rack.machineEditor != nullptr && rack.machineEditorId == firstId && saved(rack.engine) == beforeView);
            rack.closeEditors(); rack.resized();
            // Mono routes require visible wiring. Use the actual row menu, including
            // its retained endpoint and channel checks, before the queued graph edit.
            const auto postInsertAction = [&](const juce::String& channel, const juce::String& id, int action)
            {
                cabinet->select(channel);
                if (cabinet->hasSimpleMixerPresentation()) cabinet->toggleRackWiring();
                auto* row = cabinet->card(id);
                if (!cabinet->isMixerView() || cabinet->hasSimpleMixerPresentation() || cabinet->selectedMixerChannel()!=channel
                    || !row || !row->isVisible() || row->face != SignalCabinet::Card::Face::insert
                    || !row->more.isVisible() || !row->more.isEnabled() || juce::Component::getCurrentlyModalComponent()) return false;
                row->more.onClick();
                auto* menu = juce::Component::getCurrentlyModalComponent();
                if (!menu || menu->getName() != "menu") return false;
                menu->exitModalState(action);
                return true;
            };
            constexpr int moveDown = 4, removeInsert = 5;
            const auto beforeMove = saved(rack.engine);
            const bool moved = postInsertAction(leftId, firstId, moveDown) && dispatchPostedAction() && dispatchPostedAction();
            const auto& reordered = cabinet->deskProjection();
            auto expected = routes;
            expected.erase(expected.begin()+2,expected.begin()+5);
            expected.push_back({sharedId,0,lastId,0,0}); expected.push_back({lastId,0,firstId,0,0}); expected.push_back({firstId,0,leftId,0,3});
            const auto sameEdges = [](auto a, auto b)
            {
                const auto less = [](const auto& x, const auto& y)
                { return std::tie(x.source,x.sourceChannel,x.destination,x.destinationChannel,x.inputPort)
                    < std::tie(y.source,y.sourceChannel,y.destination,y.destinationChannel,y.inputPort); };
                std::sort(a.begin(),a.end(),less); std::sort(b.begin(),b.end(),less); return a == b;
            };
            check("mono INSERT move rewires only L and retains R edges target port and original processor",
                moved && reordered.strip(leftId)->inserts == std::vector<juce::String>{lastId,firstId}
                && sameEdges(rack.engine.routingConnections(),expected)
                && rack.engine.lanes[0]->slots[1]->processor.get() == firstProcessor);
            check("mono INSERT move undo restores exact prior sound document",
                rack.undoLastStructureEdit().isEmpty() && saved(rack.engine) == beforeMove);
            const auto beforeDelete = saved(rack.engine);
            const bool deleted = postInsertAction(rightLaneId, rightId, removeInsert) && dispatchPostedAction() && dispatchPostedAction();
            expected = routes; expected.erase(expected.begin()+5,expected.begin()+7); expected.push_back({sharedId,1,rightLaneId,1,5});
            check("mono INSERT delete splices R at its real input port without adding L wires or touching the left chain",
                deleted && rack.engine.lanes[1]->slots.empty() && sameEdges(rack.engine.routingConnections(),expected));
            check("mono INSERT delete undo restores exact prior machines states and wiring",
                rack.undoLastStructureEdit().isEmpty() && saved(rack.engine) == beforeDelete);
            // Adding another used output invalidates exclusive ownership. A
            // stale rack callback must not now splice away the shared machine.
            const bool staleDelete = postInsertAction(leftId, firstId, removeInsert);
            auto split = rack.engine.routingConnections(); split.push_back({firstId,1,rightLaneId,1,6});
            rack.mutateGraph([&] { rack.engine.setRoutingConnections(split); });
            const auto beforeStale = saved(rack.engine);
            const bool dispatched = staleDelete && dispatchPostedAction() && dispatchPostedAction();
            const auto* splitStrip = cabinet->deskProjection().strip(leftId);
            check("split output remains PATCH and a stale mono INSERT command cannot mutate it",
                dispatched && saved(rack.engine) == beforeStale && splitStrip
                && splitStrip->inserts == std::vector<juce::String>{lastId}
                && std::find(cabinet->deskProjection().external.begin(),cabinet->deskProjection().external.end(),firstId)
                    != cabinet->deskProjection().external.end());
        }
    }
    // Real Generic editor focus and ComponentPeer key bubbling on the fixture's
    // private desktop. These local processors never open a device or vendor.
    for (bool redo : {false, true}) for (bool descendant : {false, true})
    {
        auto instance = std::make_unique<RackView>(true, false);
        auto& rack = *instance; rack.stopTimer(); rack.setSize(1040, 720);
        rack.setWorkspaceNavigationExternal(true); rack.showAuthoringNodes(true);
        auto slot = rack.library.builtin("Trim");
        auto processor = std::make_unique<ShortcutFocusProcessor>(); auto* originalProcessor = processor.get();
        slot->processor = std::move(processor); const auto id = slot->instanceId;
        rack.engine.lanes[0]->slots.push_back(std::move(slot));
        const std::vector<ProcessGraph::RouteConnection> serial{
            {"INPUT",0,id,0,0},{"INPUT",1,id,1,0},{id,0,"OUTPUT",0,0},{id,1,"OUTPUT",1,0}};
        const std::vector<ProcessGraph::RouteConnection> direct{
            {"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}};
        rack.engine.setRoutingConnections(serial); rack.rebuild();
        const bool edited = rack.editRouting(direct).isEmpty();
        const bool historyReady = edited && (!redo || rack.undoLastStructureEdit().isEmpty());
        rack.editSlot(0, 0); rack.setVisible(true); rack.addToDesktop(0);
        auto* foreign = rack.foreignEditorContent();
        std::function<juce::Slider*(juce::Component*)> findSlider = [&](juce::Component* root) -> juce::Slider*
        {
            if (auto* slider = dynamic_cast<juce::Slider*>(root)) return slider;
            if (root) for (auto* child : root->getChildren()) if (auto* found = findSlider(child)) return found;
            return nullptr;
        };
        auto* target = descendant ? static_cast<juce::Component*>(findSlider(foreign)) : foreign;
        if (target) { target->setWantsKeyboardFocus(true); target->grabKeyboardFocus(); }
        const bool focused = target && dispatchPostedAction() && target->hasKeyboardFocus(false);
        const auto suffix = juce::String(redo ? " redo" : " undo") + (descendant ? " slider" : " root");
        const auto before = rack.engine.routingConnections(); const auto revision = rack.graphRevision;
        auto* history = rack.routingUndo.get(); juce::Component::SafePointer<juce::Component> editor(foreign);
        const float parameter = originalProcessor->value->get();
        const bool admitted = historyReady && focused && dynamic_cast<juce::GenericAudioProcessorEditor*>(foreign)
            && editor && history && (redo ? rack.canRedoRouting() : rack.canUndoStructure())
            && !rack.engine.running && !rack.engine.device;
        check("generic focus fixture admitted" + suffix, admitted);
        const juce::KeyPress key('Z', juce::ModifierKeys::commandModifier
            | (redo ? juce::ModifierKeys::shiftModifier : 0), 0);
        const bool handled = admitted && rack.getPeer()->handleKeyPress(key);
        const bool retained = admitted && !handled && rack.engine.routingConnections() == before && rack.graphRevision == revision
            && rack.routingUndo.get() == history && editor && rack.foreignEditorContent() == editor.getComponent()
            && originalProcessor == rack.engine.lanes[0]->slots[0]->processor.get() && originalProcessor->value->get() == parameter
            && (redo ? rack.canRedoRouting() : rack.canUndoStructure());
        check("generic unhandled key preserves cabinet context" + suffix, retained);
        // RackView itself is not keyboard-focusable. Use the real host undo
        // button, which is outside the plugin content and has keyboard focus.
        rack.undoStructure.grabKeyboardFocus();
        const bool hostFocused = dispatchPostedAction() && rack.undoStructure.hasKeyboardFocus(false);
        check("host undo button focus admitted" + suffix, hostFocused);
        const bool hostHandled = retained && hostFocused && rack.getPeer()->handleKeyPress(key);
        check("host focus still changes only actual wires" + suffix, hostHandled
            && rack.engine.routingConnections() == (redo ? direct : serial) && !editor && !rack.foreignEditorContent()
            && originalProcessor == rack.engine.lanes[0]->slots[0]->processor.get() && originalProcessor->value->get() == parameter
            && (redo ? rack.canUndoStructure() : rack.canRedoRouting()) && !rack.engine.running && !rack.engine.device);
        rack.setVisible(false); rack.removeFromDesktop();
    }
    auto* result = new juce::DynamicObject();
    result->setProperty("colourQualityFixture",colourQualityFixture);
    result->setProperty("eqPickerSearches",juce::var(eqPickerSearches));
    result->setProperty("suite", "authoring-structure-undo"); result->setProperty("count", cases.size());
    result->setProperty("failed", failed); result->setProperty("cases", juce::var(cases));
    result->setProperty("offscreen", false); result->setProperty("privatePeerFocusFixture", true); result->setProperty("physicalStreams", false);
    return juce::var(result);
}
} // namespace aura
