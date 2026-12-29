#include "ui/SessionAuthoring.h"
#include "transport/WorkerProcess.h"
#include "transport/SystemRoute.h"
#include "ui/Lv2ParameterEditor.h"
#include <cmath>

namespace aura
{
struct SessionAuthoringTestAccess
{
    static RackView& view(SessionAuthoring& worker) { return *worker.rack; }
    static RackView* draft(SessionAuthoring& worker) { return worker.rack.get(); }
    static HANDLE snapshotHandle(SessionAuthoring& worker) { return worker.snapshot.file; }
    static HANDLE exchangeSnapshotHandle(SessionAuthoring& worker, HANDLE handle)
    { const auto previous = worker.snapshot.file; worker.snapshot.file = handle; return previous; }
};
namespace
{
class GenericInputFixture final : public juce::GenericAudioProcessorEditor
{
public:
    explicit GenericInputFixture(juce::AudioProcessor& processor) : GenericAudioProcessorEditor(processor)
    { addAndMakeVisible(draftText); draftText.setBounds(2, 2, 96, 22); }
    juce::TextEditor draftText;
};
class ReentryFixture final : public EffectBase
{
public:
    ReentryFixture(std::function<void()> editor, std::function<void()> state, bool oversize = false, bool genericInput = false)
        : editorCall(std::move(editor)), stateCall(std::move(state)), oversized(oversize), inputFixture(genericInput)
    { addParameter(new juce::AudioParameterFloat("value", "Value", 0.0f, 1.0f, .5f)); }
    const juce::String getName() const override { return "Authoring reentry fixture"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    juce::AudioProcessorEditor* createEditor() override
    { getParameters()[0]->setValueNotifyingHost(.8f); editorCall(); return inputFixture ? new GenericInputFixture(*this) : new juce::GenericAudioProcessorEditor(*this); }
    void getStateInformation(juce::MemoryBlock& block) override
    { stateCall(); const float value = getParameters()[0]->getValue(); block.replaceAll(&value, sizeof(value)); if (oversized) block.setSize(8 * 1024 * 1024 + 1); }
    void setStateInformation(const void*, int) override {}
private:
    std::function<void()> editorCall, stateCall; bool oversized, inputFixture;
};
bool dispatchPending()
{
    // Prove the posted FIFO action returned. Native paint/window messages or
    // a momentarily empty queue are not proof of callAsync completion.
    auto completed = std::make_shared<bool>(false);
    if (!juce::MessageManager::callAsync([completed] { *completed = true; })) return false;
    MSG msg{}; const auto deadline = GetTickCount64() + 2000;
    while (!*completed && GetTickCount64() < deadline)
    {
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        { if (msg.message != WM_QUIT) { TranslateMessage(&msg); DispatchMessageW(&msg); } }
        else Sleep(1);
    }
    return *completed;
}
}
juce::var runSessionAuthoringTests(const juce::File& executable, const juce::File& evidence)
{
    const auto directory = evidence.getChildFile("authoring-cases-" + juce::Uuid().toString()); directory.createDirectory();
    juce::Array<juce::var> checks, diagnostics; int failed = 0; bool allRecovered = true;
    auto check = [&](const juce::String& name, bool ok)
    {
        auto* c = new juce::DynamicObject(); c->setProperty("name", name); c->setProperty("passed", ok);
        checks.add(juce::var(c)); if (!ok) ++failed;
    };
    auto config = [&](const juce::String& name, const juce::File& input)
    {
        auto* c = new juce::DynamicObject(); c->setProperty("schema", 1); c->setProperty("session", input == juce::File() ? juce::String() : input.getFullPathName());
        c->setProperty("snapshot", directory.getChildFile(name + ".aura").getFullPathName());
        const auto file = directory.getChildFile(name + "-config.json"); file.replaceWithText(juce::JSON::toString(juce::var(c))); return file;
    };
    auto await = [](auto predicate, DWORD budget = 3000)
    { const auto until = GetTickCount64() + budget; do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() < until); return false; };
    auto reload = [&](const juce::File& file, float reference)
    {
        transport::WorkerProcess worker;
        const bool launched = worker.launch(executable.getFullPathName().toWideCharPointer(), file.getFullPathName().toWideCharPointer());
        bool good = launched && await([&] { return worker.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        transport::Packet output{}; uint64_t dropped = 0;
        for (uint64_t n = 1; good && n <= 12; ++n)
        {
            transport::Packet input{}; input.sequence = n; input.count = transport::frames;
            for (auto& channel : input.audio) channel.fill(.2f);
            good &= transport::push(worker.channel()->input, input) && await([&] { return transport::renderAt(worker.channel()->output, n, output, dropped); });
        }
        good &= std::abs(output.audio[0][255] - reference) < 2e-6 && std::abs(output.audio[1][255] - reference) < 2e-6;
        auto* observation = new juce::DynamicObject(); observation->setProperty("file", file.getFileName());
        observation->setProperty("actualLeft", output.audio[0][255]); observation->setProperty("actualRight", output.audio[1][255]);
        observation->setProperty("reference", reference); observation->setProperty("initializationError", juce::String(worker.snapshot().initializationError));
        diagnostics.add(juce::var(observation));
        good &= worker.stop(); allRecovered &= worker.snapshot().cleanupComplete;
        return good && !worker.snapshot().forced && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 0;
    };
    const auto findSlider = [](auto&& self, juce::Component& root, const std::function<bool(juce::Slider&)>& match) -> juce::Slider*
    {
        if (auto* slider = dynamic_cast<juce::Slider*>(&root); slider && match(*slider)) return slider;
        for (auto* child : root.getChildren()) if (auto* found = self(self, *child, match)) return found;
        return nullptr;
    };
    const auto editSlider = [](juce::Slider& slider, const juce::String& value) -> juce::TextEditor*
    {
        slider.showTextBox();
        for (auto* child : slider.getChildren())
            if (auto* label = dynamic_cast<juce::Label*>(child))
                if (auto* editor = label->getCurrentTextEditor())
                { editor->setText(value, false); editor->grabKeyboardFocus(); return editor; }
        return nullptr;
    };
    const auto clickButton = [](auto&& self, juce::Component& root, const juce::String& id) -> bool
    {
        if (root.getComponentID() == id)
        {
            auto* button = dynamic_cast<juce::Button*>(&root);
            if (!button || !button->isShowing() || !button->isEnabled()) return false;
            button->triggerClick();
            return dispatchPending();
        }
        for (auto* child : root.getChildren()) if (self(self, *child, id)) return true;
        return false;
    };
    const auto showNodes = [&](RackView& rack)
    {
        return !rack.authoringMixerView() || (clickButton(clickButton, rack, "cabinet-view-tools")
            && clickButton(clickButton, rack, "cabinet-node-tab") && !rack.authoringMixerView());
    };
    for (bool hostMix : {false, true})
    {
        const auto stem = hostMix ? "key-host-mix" : "key-native-parameter";
        SessionAuthoring worker; const auto status = directory.getChildFile(juce::String(stem) + "-status.json");
        const bool started = worker.start(config(stem, {}), status, executable);
        check(hostMix ? "HOST MIX keyboard case starts real authoring" : "native parameter keyboard case starts real authoring", started);
        if (started && !worker.terminal())
        {
            auto& rack = SessionAuthoringTestAccess::view(worker);
            rack.mutateGraph([&] { rack.engine.lanes[0]->slots.push_back(rack.library.builtin("Trim")); });
            auto* slot = rack.engine.lanes[0]->slots[0].get();
            auto* parameter = dynamic_cast<juce::RangedAudioParameter*>(slot->processor->getParameters()[0]);
            juce::Slider* slider = nullptr;
            if (hostMix)
            {
                // The unpatched Trim is on the node surface, with its host controls folded.
                if (showNodes(rack) && clickButton(clickButton, rack, "authoring-node-0-0-utilities"))
                    slider = findSlider(findSlider, rack, [](auto& s) { return s.getComponentID() == "authoring-node-0-0-host-mix"
                        && s.isShowing() && s.isEnabled(); });
            }
            else
            {
                rack.editSlot(0, 0); auto* editor = slot->processor->getActiveEditor();
                if (editor) slider = findSlider(findSlider, *editor, [](auto&) { return true; });
            }
            auto* text = slider ? editSlider(*slider, hostMix ? "35 %" : "-7 dB") : nullptr;
            auto* peer = rack.getPeer();
            const bool focused = text && text->hasKeyboardFocus(true) && peer;
            check(hostMix ? "HOST MIX value is typed without Enter in an actual focused editor" : "native parameter value is typed without Enter in an actual focused editor", focused);
            const bool used = focused && peer->handleKeyPress(juce::KeyPress(hostMix ? 'S' : 's', juce::ModifierKeys::commandModifier, 0));
            check(hostMix ? "focused HOST MIX Ctrl+S reaches cabinet save" : "focused native parameter Ctrl+S reaches cabinet save", used);
            check(hostMix ? "Ctrl+S synchronously commits current HOST MIX text" : "Ctrl+S synchronously commits current native parameter text",
                hostMix ? std::abs(slot->hostMix.load() - .35f) < 1e-6f
                        : parameter && std::abs(parameter->convertFrom0to1(parameter->getValue()) + 7.f) < 1e-6f);
            const bool finished = worker.service();
            const auto file = directory.getChildFile(juce::String(stem) + ".aura");
            const auto state = juce::JSON::parse(file);
            Engine fresh; PluginLibrary library; juce::String error;
            bool loaded = state.isObject() && (error = fresh.loadSession(state, library)).isEmpty()
                && !fresh.lanes.empty() && fresh.lanes[0]->slots.size() == 1;
            if (loaded)
            {
                auto* restored = dynamic_cast<juce::RangedAudioParameter*>(fresh.lanes[0]->slots[0]->processor->getParameters()[0]);
                loaded = hostMix ? std::abs(fresh.lanes[0]->slots[0]->hostMix.load() - .35f) < 1e-6f
                    : restored && std::abs(restored->convertFrom0to1(restored->getValue()) + 7.f) < 1e-6f;
            }
            check(hostMix ? "keyboard save exports current HOST MIX and restores it in a fresh graph" : "keyboard save exports current native parameter and restores it in a fresh graph",
                used && finished && worker.terminal() && worker.exitCode() == 0 && loaded
                && bool(juce::JSON::parse(status)["sessionSnapshotSaved"]));
            if (!worker.terminal()) { worker.requestCancel(); worker.service(); }
        }
    }
    {
        SessionAuthoring worker;
        const bool started = worker.start(config("key-generic", {}), directory.getChildFile("key-generic-status.json"), executable);
        check("Generic editor keyboard boundary starts real authoring", started);
        if (started && !worker.terminal())
        {
            auto& rack = SessionAuthoringTestAccess::view(worker);
            rack.mutateGraph([&] { auto slot = rack.library.builtin("Trim"); slot->processor = std::make_unique<ReentryFixture>([] {}, [] {}, false, true); rack.engine.lanes[0]->slots.push_back(std::move(slot)); });
            auto* processor = rack.engine.lanes[0]->slots[0]->processor.get(); rack.editSlot(0, 0);
            auto* editor = dynamic_cast<GenericInputFixture*>(processor->getActiveEditor());
            auto* text = editor ? &editor->draftText : nullptr;
            if (text) { text->setText("0.7", false); text->grabKeyboardFocus(); }
            const float before = processor->getParameters()[0]->getValue();
            const bool focused = text && text->hasKeyboardFocus(true) && rack.getPeer();
            const bool used = focused && rack.getPeer()->handleKeyPress(juce::KeyPress('s', juce::ModifierKeys::commandModifier, 0));
            check("unconsumed Ctrl+S in a Generic editor keeps its text and parameter contract", focused && !used && text->getText() == "0.7"
                && processor->getParameters()[0]->getValue() == before && !worker.service() && !worker.terminal());
            worker.requestCancel(); worker.service();
        }
    }
    {
        SessionAuthoring worker;
        const bool started = worker.start(config("key-busy", {}), directory.getChildFile("key-busy-status.json"), executable);
        check("busy keyboard boundary starts real authoring", started);
        if (started && !worker.terminal())
        {
            auto& rack = SessionAuthoringTestAccess::view(worker); rack.grabKeyboardFocus();
            rack.mutateGraph([&] { if (auto* peer = rack.getPeer()) peer->handleKeyPress(juce::KeyPress('s', juce::ModifierKeys::commandModifier, 0)); });
            check("Ctrl+S during an owned operation cannot start saving or finish the draft", !worker.service() && !worker.terminal()
                && SessionAuthoringTestAccess::draft(worker) == &rack && directory.getChildFile("key-busy.aura").getSize() == 0);
            worker.requestCancel(); worker.service();
        }
    }
    {
        SessionAuthoring worker;
        check("new session starts isolated authoring window", worker.start(config("new", {}), directory.getChildFile("new-status.json"), executable));
        if (!worker.terminal())
        {
            auto& rack = SessionAuthoringTestAccess::view(worker);
            check("authoring hides engine start and separate open", rack.isAuthoring() && !rack.start.isVisible() && !rack.load.isVisible());
            rack.audioSettings(); rack.startStop();
            check("public hardware actions are rejected in authoring", !rack.engine.running && !rack.engine.device && !rack.settingsWindow);
            const auto chooseMenu = [&](const juce::String& button, int action)
            {
                if (juce::Component::getCurrentlyModalComponent() || !clickButton(clickButton, rack, button)) return false;
                auto* menu = juce::Component::getCurrentlyModalComponent();
                if (!menu || menu->getName() != "menu" || !rack.isParentOf(menu)) return false;
                menu->exitModalState(action);
                return dispatchPending() && dispatchPending();
            };
            // Empty channel / manual wiring leaves both channels independent.
            const bool firstChannel = showNodes(rack) && chooseMenu("cabinet-add-channel", 2);
            check("first channel reveals the reserved storage lane without opening audio", firstChannel && rack.engine.lanes.size() == 1
                && bool(rack.engine.lanes[0]->sessionRecord["cabinetVisible"]) && !rack.engine.running);
            const bool secondChannel = chooseMenu("cabinet-add-channel", 2);
            check("second channel adds an independent visible mixer without opening audio", secondChannel && rack.engine.lanes.size() == 2
                && bool(rack.engine.lanes[1]->sessionRecord["cabinetVisible"]) && !rack.engine.running);
            rack.mutateGraph([&] { rack.engine.lanes[0]->slots.push_back(rack.library.builtin("Trim")); rack.engine.lanes[0]->slots.push_back(rack.library.builtin("Warmth")); });
            rack.moveSlot(0, 0, 1); const bool moveDone = dispatchPending();
            check("queued serial move executes on current graph", moveDone && rack.engine.lanes[0]->slots[0]->builtin == "Warmth");
            rack.deleteSlot(0, 0); const bool removeDone = dispatchPending();
            check("queued effect removal uses current graph", removeDone && rack.engine.lanes[0]->slots.size() == 1 && rack.engine.lanes[0]->slots[0]->builtin == "Trim");
            rack.deleteSlot(0, 0);
            rack.mutateGraph([&] { rack.engine.lanes[0]->slots.clear(); rack.engine.lanes[0]->slots.push_back(rack.library.builtin("High-pass")); });
            dispatchPending();
            check("old queued slot removal cannot delete replacement graph", rack.engine.lanes[0]->slots.size() == 1 && rack.engine.lanes[0]->slots[0]->builtin == "High-pass");
            const auto retainedLane = rack.engine.lanes.back()->instanceId;
            rack.deleteLane(1); rack.mutateGraph([] {}); const bool laneRemovalDone = dispatchPending();
            check("old queued bus removal is rejected after graph revision changes", laneRemovalDone
                && rack.engine.lanes.size() == 2 && rack.engine.lanes.back()->instanceId == retainedLane);
            rack.setSize(1100, 740);
            check("minimum editor actions fit", rack.getLocalBounds().contains(rack.save.getBounds()) && rack.getLocalBounds().contains(rack.settings.getBounds()) && !rack.save.getBounds().intersects(rack.settings.getBounds()));
            check("minimum native graph screenshot", rack.screenshot(directory.getChildFile("authoring-small.png")).isEmpty());
            const bool exitOffered = chooseMenu("authoring-rack-menu", 3);
            auto* consent = exitOffered ? dynamic_cast<juce::AlertWindow*>(juce::Component::getCurrentlyModalComponent()) : nullptr;
            auto* discard = consent ? consent->getButton(2) : nullptr;
            const bool canDiscard = discard && discard->isShowing() && discard->isEnabled()
                && discard->getButtonText() == juce::String::fromUTF8("放弃本次修改");
            if (canDiscard) discard->triggerClick();
            const bool discarded = canDiscard && await([&] { return dispatchPending() && !rack.authoringBusy(); });
            check("cancel action completes without saved result", discarded && worker.service() && worker.exitCode() == 0 && directory.getChildFile("new.aura").getSize() == 0);
            juce::String error; const auto result = SystemRoute::readStatus(directory.getChildFile("new-status.json"), error);
            check("cancel publishes truthful terminal status", error.isEmpty() && result["phase"].toString() == "stopped" && !bool(result["sessionSnapshotSaved"]));
        }
    }
#if AURA_CONTROL_FORMAT_FIXTURES
    const juce::File build(AURA_CONTROL_FIXTURE_ROOT);
    for (const auto& name : {juce::String("clap"), juce::String("vst3"), juce::String("lv2")})
    {
        const auto bundle = name == "clap" ? build.getChildFile("Release/AuraClapProbe.clap")
            : build.getChildFile("AuraProbe_artefacts/Release/" + name.toUpperCase() + "/Aura Probe." + name);
        PluginLibrary library; const auto found = library.scan(bundle);
        check(name + " controlled plugin discovered", !found.isEmpty()); if (found.isEmpty()) continue;
        Engine initial; initial.protection = false;
        initial.lanes[0]->slots.push_back(library.create(found[0], 48000, 256));
        const auto input = directory.getChildFile(name + "-input.aura"); input.replaceWithText(juce::JSON::toString(initial.session()));
        const auto original = input.loadFileAsString();
        SessionAuthoring worker; const auto status = directory.getChildFile(name + "-status.json");
        check(name + " existing graph loads in authoring worker", worker.start(config(name, input), status, executable));
        if (worker.terminal()) continue;
        auto& rack = SessionAuthoringTestAccess::view(worker);
        rack.mutateGraph([&]
        {
            rack.engine.lanes[0]->gainDb = -6; rack.engine.lanes[0]->name = "Edited listening chain";
            rack.engine.lanes[0]->slots.push_back(rack.library.builtin("Trim"));
            rack.engine.addLane(); rack.engine.lanes.back()->mute = true;
        });
        rack.editSlot(0, 0);
        if (name == "lv2")
        {
            // Isolated authoring embeds the machine in its cabinet; it no
            // longer creates a separate DocumentWindow for the plugin UI.
            const auto containsLv2 = [](auto&& self, juce::Component& component) -> bool
            {
                if (dynamic_cast<Lv2ParameterEditor*>(&component)) return true;
                for (auto* child : component.getChildren()) if (self(self, *child)) return true;
                return false;
            };
            check("actual LV2 graph editor uses hosted parameter UI inside its cabinet", containsLv2(containsLv2, rack));
        }
        auto& parameters = rack.engine.lanes[0]->slots[0]->processor->getParameters();
        juce::AudioProcessorParameter* gainParameter = nullptr;
        for (auto* parameter : parameters) if (parameter->getName(80) == "Gain") gainParameter = parameter;
        check(name + " real Gain parameter API exists", gainParameter != nullptr);
        if (gainParameter) gainParameter->setValueNotifyingHost(.8f);
        auto* parameterObservation = new juce::DynamicObject(); parameterObservation->setProperty("format", name);
        juce::Array<juce::var> parameterList;
        for (auto* parameter : parameters) { auto* entry = new juce::DynamicObject(); entry->setProperty("name", parameter->getName(80)); entry->setProperty("value", parameter->getValue()); parameterList.add(juce::var(entry)); }
        parameterObservation->setProperty("parameters", juce::var(parameterList)); diagnostics.add(juce::var(parameterObservation));
        rack.save.onClick();
        check(name + " production save action finalizes true plugin state", worker.service() && worker.exitCode() == 0);
        juce::String error; const auto result = SystemRoute::readStatus(status, error);
        check(name + " saved terminal status matches real snapshot", error.isEmpty() && bool(result["sessionSnapshotSaved"]) && result["phase"].toString() == "stopped");
        check(name + " original input byte content retained", input.loadFileAsString() == original);
        const auto saved = directory.getChildFile(name + ".aura"); const auto graph = juce::JSON::parse(saved);
        check(name + " saved serial and parallel structure is real", graph["lanes"].isArray() && graph["lanes"].getArray()->size() == 2
            && graph["lanes"][0]["slots"].getArray()->size() == 2 && bool(graph["lanes"][1]["mute"]));
        const float gain = name == "clap" ? 1.6f : .8f;
        check(name + " new owned DSP worker actually processes edited graph", reload(saved, .2f * gain * juce::Decibels::decibelsToGain(-6.0f)));
        if (name == "lv2")
        {
            // A genuinely processed legacy state has Gain .8 in opaque state,
            // while a new JUCE instance's patch cache still starts at .5.
            Engine processed; check("legacy LV2 source graph loads", processed.loadSession(graph, library).isEmpty() && processed.prepare(48000, 256).isEmpty());
            juce::AudioBuffer<float> samples(2, 256); for (int channel = 0; channel < 2; ++channel) juce::FloatVectorOperations::fill(samples.getWritePointer(channel), .2f, 256);
            processed.process(samples.getArrayOfReadPointers(), 2, samples.getArrayOfWritePointers(), 2, 256); processed.release();
            auto opaqueLegacy = processed.session(); opaqueLegacy["lanes"][0]["slots"][0].getDynamicObject()->removeProperty("hostParameters");
            const auto opaqueLegacyFile = directory.getChildFile("lv2-processed-legacy.aura"); opaqueLegacyFile.replaceWithText(juce::JSON::toString(opaqueLegacy));
            check("processed legacy opaque LV2 state survives fresh prepare without default cache overwrite", reload(opaqueLegacyFile, .2f * .8f * juce::Decibels::decibelsToGain(-6.0f)));
            SessionAuthoring untouched;
            check("untouched legacy LV2 authoring starts", untouched.start(config("lv2-untouched-legacy", opaqueLegacyFile), directory.getChildFile("lv2-untouched-legacy-status.json"), executable));
            if (!untouched.terminal())
            {
                SessionAuthoringTestAccess::view(untouched).save.onClick();
                check("untouched legacy LV2 save completes", untouched.service() && untouched.exitCode() == 0);
                check("untouched legacy save cannot promote unconfirmed default patch cache", reload(directory.getChildFile("lv2-untouched-legacy.aura"), .2f * .8f * juce::Decibels::decibelsToGain(-6.0f)));
            }
            const auto& values = graph["lanes"][0]["slots"][0]["hostParameters"]["values"];
            check("LV2 host overlay contains bounded stable ID values", values.isArray() && values.getArray()->size() == 2);
            if (values.isArray() && values.getArray()->size() == 2)
            {
                auto shuffled = graph.clone(); shuffled["lanes"][0]["slots"][0]["hostParameters"]["values"].getArray()->swap(0, 1);
                shuffled["lanes"][0]["slots"][0]["hostParameters"]["ids"].getArray()->swap(0, 1);
                const auto shuffledFile = directory.getChildFile("lv2-shuffled.aura"); shuffledFile.replaceWithText(juce::JSON::toString(shuffled));
                check("LV2 normalized values restore by ID despite serialized ordering", reload(shuffledFile, .2f * .8f * juce::Decibels::decibelsToGain(-6.0f)));
                auto changed = graph.clone(); changed["lanes"][0]["slots"][0]["hostParameters"]["ids"].getArray()->getReference(0) = "unknown-fixture-id";
                changed["lanes"][0]["slots"][0]["hostParameters"]["values"][0].getDynamicObject()->setProperty("id", "unknown-fixture-id");
                Engine missing; check("changed LV2 ID set is visible missing plugin", missing.loadSession(changed, library).isEmpty() && missing.hasMissing()
                    && missing.lanes[0]->slots[0]->error.contains("identity set"));
                juce::String retainedError; const auto retained = missing.session(&retainedError);
                check("missing LV2 state retains parameter overlay for round trip", retainedError.isEmpty() && juce::JSON::toString(retained["lanes"][0]["slots"][0]["hostParameters"])
                    == juce::JSON::toString(changed["lanes"][0]["slots"][0]["hostParameters"]));
                auto duplicate = graph.clone(); duplicate["lanes"][0]["slots"][0]["hostParameters"]["values"].getArray()->getReference(1)
                    = duplicate["lanes"][0]["slots"][0]["hostParameters"]["values"][0].clone();
                Engine reject; check("duplicate LV2 IDs rejected before graph mutation", reject.loadSession(duplicate, library).isNotEmpty() && reject.lanes.size() == 1 && reject.lanes[0]->slots.empty());
                auto invalid = graph.clone(); invalid["lanes"][0]["slots"][0]["hostParameters"]["values"][0].getDynamicObject()->setProperty("value", 1.5);
                check("out of range LV2 normalized value is rejected", reject.loadSession(invalid, library).isNotEmpty());
                auto legacy = graph.clone(); legacy["lanes"][0]["slots"][0].getDynamicObject()->removeProperty("hostParameters");
                legacy.getDynamicObject()->setProperty("schema", 1);
                legacy.getDynamicObject()->removeProperty("deviceBindings");
                for (auto& lane : *legacy["lanes"].getArray())
                    for (auto& slot : *lane["slots"].getArray())
                    { slot.getDynamicObject()->removeProperty("identity"); slot.getDynamicObject()->removeProperty("locator"); }
                check("old schema1 session without overlay still loads", reject.loadSession(legacy, library).isEmpty() && !reject.hasMissing());
            }
            SessionAuthoring bypassWorker; const auto bypassStatus = directory.getChildFile("lv2-bypass-status.json");
            check("LV2 bypass port edit authoring starts", bypassWorker.start(config("lv2-bypass", saved), bypassStatus, executable));
            if (!bypassWorker.terminal())
            {
                auto& bypassRack = SessionAuthoringTestAccess::view(bypassWorker); juce::AudioProcessorParameter* bypassParameter = nullptr;
                for (auto* parameter : bypassRack.engine.lanes[0]->slots[0]->processor->getParameters()) if (parameter->getName(80) == "Bypass") bypassParameter = parameter;
                check("LV2 fixture bypass control port exists", bypassParameter != nullptr);
                if (bypassParameter) bypassParameter->setValueNotifyingHost(1.0f);
                bypassRack.save.onClick(); check("LV2 pending bypass port save completes", bypassWorker.service() && bypassWorker.exitCode() == 0);
                check("LV2 port cache survives prepare instance recreation", reload(directory.getChildFile("lv2-bypass.aura"), .2f * juce::Decibels::decibelsToGain(-6.0f)));
            }
        }
    }
#endif
    {
        SessionAuthoring worker;
        check("reentry fixture authoring starts", worker.start(config("reentry", {}), directory.getChildFile("reentry-status.json"), executable));
        if (!worker.terminal())
        {
            auto& rack = SessionAuthoringTestAccess::view(worker); bool safe = true, finalizing = false; int editorCalls = 0, stateCalls = 0;
            rack.mutateGraph([&]
            {
                auto slot = rack.library.builtin("Trim"); slot->processor = std::make_unique<ReentryFixture>([&]
                {
                    ++editorCalls;
                    auto* identity = rack.engine.lanes[0]->slots[0]->processor.get();
                    rack.deleteSlot(0, 0); dispatchPending();
                    safe &= rack.engine.lanes[0]->slots.size() == 1 && rack.engine.lanes[0]->slots[0]->processor.get() == identity;
                    rack.mutateGraph([&] { safe = false; rack.engine.lanes.clear(); });
                    rack.editSlot(0, 0);
                    rack.save.onClick(); safe &= rack.authoringBusy() && !worker.service() && !worker.terminal();
                }, [&]
                {
                    // Installation undo and save preflight also capture state.
                    // Exercise late cancellation only inside the finalizer.
                    if (!finalizing) return;
                    ++stateCalls; worker.requestCancel(); safe &= !worker.service() && !worker.terminal();
                });
                rack.engine.lanes[0]->slots.push_back(std::move(slot));
            });
            rack.editSlot(0, 0);
            check("nested graph removal edit and service cannot destroy live createEditor stack", safe && editorCalls == 1 && !worker.terminal());
            // The nested save is correctly refused while createEditor is busy.
            // Request a legal save after that stack and its preflight return.
            rack.save.onClick(); finalizing = true;
            const bool completed = worker.service();
            const auto status = juce::JSON::parse(directory.getChildFile("reentry-status.json"));
            check("committed save executes once despite nested late close and state service", completed && worker.exitCode() == 0 && safe && stateCalls == 1
                && status["reason"].toString() == "session-saved" && bool(status["sessionSnapshotSaved"]));
            juce::MemoryBlock state; float value = 0; const auto saved = juce::JSON::parse(directory.getChildFile("reentry.aura"));
            const auto* lanes = saved["lanes"].getArray();
            const auto* slots = lanes && !lanes->isEmpty() ? lanes->getReference(0)["slots"].getArray() : nullptr;
            const bool valid = slots && !slots->isEmpty()
                && state.fromBase64Encoding(slots->getReference(0)["state"].toString()) && state.getSize() == sizeof(value);
            if (valid) std::memcpy(&value, state.getData(), sizeof(value));
            check("editor final parameter survives production finalizer", valid && std::abs(value - .8f) < 1e-6);
        }
    }
    {
        SessionAuthoring worker;
        check("oversize state authoring starts", worker.start(config("oversize", {}), directory.getChildFile("oversize-status.json"), executable));
        if (!worker.terminal())
        {
            auto& rack = SessionAuthoringTestAccess::view(worker);
            rack.mutateGraph([&] { auto slot = rack.library.builtin("Trim"); slot->processor = std::make_unique<ReentryFixture>([] {}, [] {}, true); rack.engine.lanes[0]->slots.push_back(std::move(slot)); });
            rack.save.onClick();
            check("oversize state refuses save and retains the editable draft without snapshot export", !worker.service() && !worker.terminal()
                && rack.notice.contains("8 MiB") && rack.engine.lanes[0]->slots.size() == 1 && directory.getChildFile("oversize.aura").getSize() == 0);
            worker.requestCancel();
            check("rejected oversize draft can still cancel normally", worker.service() && worker.exitCode() == 0);
        }
    }
    {
        SessionAuthoring worker;
        const auto status = directory.getChildFile("save-retry-status.json");
        const bool started = worker.start(config("save-retry", {}), status, executable);
        check("save retry starts the actual authoring service", started);
        if (started && !worker.terminal())
        {
            auto* draft = SessionAuthoringTestAccess::draft(worker);
            draft->mutateGraph([&] { draft->engine.lanes[0]->slots.push_back(draft->library.builtin("Trim")); });
            auto* processor = draft->engine.lanes[0]->slots[0]->processor.get();
            draft->engine.lanes[0]->gainDb = -3;
            const auto original = SessionAuthoringTestAccess::snapshotHandle(worker);
            HANDLE restricted = INVALID_HANDLE_VALUE;
            const bool duplicated = DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &restricted,
                0, FALSE, 0) != FALSE;
            check("save retry creates a real reduced-access duplicate of its own reservation", duplicated);
            if (duplicated)
            {
                SessionAuthoringTestAccess::exchangeSnapshotHandle(worker, restricted);
                draft->save.onClick();
                const bool completed = worker.service();
                juce::String readError; const auto failedStatus = SystemRoute::readStatus(status, readError);
                const bool retained = !completed && !worker.terminal() && SessionAuthoringTestAccess::draft(worker) == draft;
                check("native snapshot write failure retains the same editable rack and processor", retained && draft->isEnabled()
                    && draft->authoringSurfaceCanResize() && draft->engine.lanes[0]->slots[0]->processor.get() == processor
                    && draft->notice.endsWith("Session snapshot write failed: 5"));
                check("native snapshot write failure reports editing without claiming a saved session", readError.isEmpty()
                    && failedStatus["phase"].toString() == "editing" && !bool(failedStatus["sessionSnapshotSaved"]));
                check("native snapshot write failure retains the reserved file handle for retry",
                    SessionAuthoringTestAccess::snapshotHandle(worker) == restricted);
                const auto released = SessionAuthoringTestAccess::exchangeSnapshotHandle(worker, original);
                if (released != INVALID_HANDLE_VALUE) CloseHandle(released);
                if (retained)
                {
                    LARGE_INTEGER zero{}; DWORD written = 0; const std::string partial(65536, 'x');
                    const bool seeded = SetFilePointerEx(original, zero, nullptr, FILE_BEGIN)
                        && WriteFile(original, partial.data(), DWORD(partial.size()), &written, nullptr) && written == partial.size();
                    check("save retry seeds only its held fresh file with an incomplete longer snapshot", seeded);
                    draft->engine.lanes[0]->gainDb = -6;
                    draft->save.onClick();
                    const bool saved = worker.service() && worker.terminal() && worker.exitCode() == 0;
                    const auto file = directory.getChildFile("save-retry.aura");
                    const auto state = juce::JSON::parse(file);
                    juce::String savedError; const auto savedStatus = SystemRoute::readStatus(status, savedError);
                    check("same save action retries with current parameters and truncates the partial tail", seeded && saved
                        && file.getSize() > 0 && file.getSize() < int64_t(partial.size()) && state.isObject()
                        && double(state["lanes"][0]["gainDb"]) == -6 && state["lanes"][0]["slots"].size() == 1);
                    check("successful retry publishes saved only after normal authoring teardown", saved && savedError.isEmpty()
                        && savedStatus["phase"].toString() == "stopped" && bool(savedStatus["sessionSnapshotSaved"])
                        && SessionAuthoringTestAccess::draft(worker) == nullptr);
                }
                else
                {
                    check("same save action retries with current parameters and truncates the partial tail", false);
                    check("successful retry publishes saved only after normal authoring teardown", false);
                }
            }
        }
    }
    {
        const auto bad = directory.getChildFile("bad-input.aura"); bad.replaceWithText("{}");
        SessionAuthoring worker;
        check("invalid input is terminal failure before editing", !worker.start(config("bad", bad), directory.getChildFile("bad-status.json"), executable) && worker.terminal() && worker.exitCode() != 0);
        check("invalid input cannot export success", directory.getChildFile("bad.aura").getSize() == 0 && bad.loadFileAsString() == "{}");
    }
    {
        const auto collision = directory.getChildFile("collision.aura"); collision.replaceWithText("foreign content");
        SessionAuthoring worker;
        check("fresh destination collision rejected", !worker.start(config("collision", {}), directory.getChildFile("collision-status.json"), executable) && worker.exitCode() != 0);
        check("foreign destination content unchanged", collision.loadFileAsString() == "foreign content");
    }
    auto* result = new juce::DynamicObject(); result->setProperty("suite", "isolated-session-authoring");
    result->setProperty("count", checks.size()); result->setProperty("failed", failed); result->setProperty("allRecovered", allRecovered); result->setProperty("checks", juce::var(checks));
    result->setProperty("diagnostics", juce::var(diagnostics)); result->setProperty("evidenceDirectory", directory.getFullPathName()); return juce::var(result);
}
}
