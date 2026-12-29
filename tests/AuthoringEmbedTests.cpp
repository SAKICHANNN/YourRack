#include "ui/SessionAuthoring.h"
#include "ui/NativeAuthoringHost.h"
#include "ui/SystemControlView.h"
#include "ui/GraphicEqEditor.h"
#include "ui/MachinePicker.h"
#include "ui/RoomSceneDesigner.h"
#include "transport/RouteProcess.h"
#include <cmath>

namespace aura
{
struct AuthoringEmbedTestAccess
{
    static void save(SessionAuthoring& author) { author.rack->save.onClick(); }
    static RackView* view(SessionAuthoring& author) { return author.rack.get(); }
};
// Kept token-identical to the existing accessors in SessionAuthoringTests.cpp.
// Reuse the same friend instead of exposing snapshot handles in production.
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
class NavigationText final : public juce::TextEditor
{
public:
    bool consume = false;
    bool keyPressed(const juce::KeyPress& key) override
    { return (consume && key.getKeyCode() == '1') || TextEditor::keyPressed(key); }
};
class NavigationGeneric final : public juce::GenericAudioProcessorEditor
{
public:
    explicit NavigationGeneric(juce::AudioProcessor& p) : GenericAudioProcessorEditor(p)
    { addAndMakeVisible(text); text.setBounds(10,10,160,24); }
    juce::TextEditor text;
};
class NavigationProcessor final : public EffectBase
{
public:
    NavigationProcessor() { addParameter(new juce::AudioParameterFloat("value","Value",0.f,1.f,.5f)); }
    const juce::String getName() const override { return "Navigation boundary"; }
    void prepareToPlay(double,int) override {}
    void processBlock(juce::AudioBuffer<float>&,juce::MidiBuffer&) override {}
    juce::AudioProcessorEditor* createEditor() override { return new NavigationGeneric(*this); }
    void getStateInformation(juce::MemoryBlock& block) override { const float value=.5f; block.replaceAll(&value,sizeof(value)); }
    void setStateInformation(const void*,int) override {}
};
class PeerTeardownFixture final : public EffectBase
{
public:
    explicit PeerTeardownFixture(std::function<void(bool)> callback) : onDestroy(std::move(callback)) {}
    ~PeerTeardownFixture() override { onDestroy(getActiveEditor() == nullptr); }
    const juce::String getName() const override { return "Peer teardown fixture"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    juce::AudioProcessorEditor* createEditor() override { return new juce::GenericAudioProcessorEditor(*this); }
    void getStateInformation(juce::MemoryBlock& block) override { const float value = .5f; block.replaceAll(&value, sizeof(value)); }
    void setStateInformation(const void*, int) override {}
private:
    std::function<void(bool)> onDestroy;
};
class ApplyCaptureProbe final : public EffectBase
{
public:
    explicit ApplyCaptureProbe(int& calls) : captures(calls) {}
    const juce::String getName() const override { return "Explicit apply capture probe"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock& block) override
    { ++captures; const float value = .5f; block.replaceAll(&value, sizeof(value)); }
    void setStateInformation(const void*, int) override {}
private:
    int& captures;
};
struct HiddenHost
{
    HWND parent = nullptr, slot = nullptr;
    HiddenHost()
    {
        parent = CreateWindowExW(0, L"STATIC", L"AURA hidden test", WS_POPUP,
            0, 0, 1200, 900, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        slot = parent ? CreateWindowExW(0, L"STATIC", L"AURA hidden slot", WS_CHILD | WS_VISIBLE,
            0, 0, 1040, 720, parent, nullptr, GetModuleHandleW(nullptr), nullptr) : nullptr;
    }
    ~HiddenHost() { if (slot) DestroyWindow(slot); if (parent) DestroyWindow(parent); }
    juce::var description()
    {
        auto* root = new juce::DynamicObject();
        root->setProperty("hwnd", juce::String(uint64_t(reinterpret_cast<uintptr_t>(slot))));
        root->setProperty("ownerPid", juce::int64(GetCurrentProcessId()));
        root->setProperty("ownerCreated", juce::String(nativeProcessCreation(GetCurrentProcess())));
        root->setProperty("nonce", juce::Uuid().toString()); return juce::var(root);
    }
};
void pump()
{
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        if (msg.message != WM_QUIT) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    Sleep(5);
}
bool childHasVisibleTopLevel(DWORD pid)
{
    struct Search { DWORD pid; bool found = false; } search{pid};
    EnumWindows([](HWND window, LPARAM value) -> BOOL
    {
        auto& s = *reinterpret_cast<Search*>(value); DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner == s.pid && IsWindowVisible(window)) s.found = true;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}
}
juce::var runAuthoringEmbedTests(const juce::File& executable, const juce::File& directory)
{
    directory.createDirectory(); juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const char* name, bool passed)
    {
        auto* c = new juce::DynamicObject(); c->setProperty("name", name); c->setProperty("passed", passed);
        cases.add(juce::var(c)); if (!passed) ++failed;
    };
    int childWidth = 0, childHeight = 0, hostDpi = 0;
    HiddenHost host;
    check("hidden parent and native slot created", host.parent && host.slot && !IsWindowVisible(host.slot));
    const auto description = host.description();
    auto config = [&](const char* name, const juce::var& embed)
    {
        auto* root = new juce::DynamicObject(); root->setProperty("schema", 1); root->setProperty("session", "");
        root->setProperty("snapshot", directory.getChildFile(juce::String(name) + ".aura").getFullPathName());
        root->setProperty("embeddedHost", embed);
        auto file = directory.getChildFile(juce::String(name) + ".json");
        file.replaceWithText(juce::JSON::toString(juce::var(root))); return file;
    };
    {
        HiddenHost presetHost;
        const auto setup = config("preset-only", presetHost.description());
        auto settings = juce::JSON::parse(setup);
        settings.getDynamicObject()->setProperty("liveDraft", true);
        const bool configured = setup.replaceWithText(juce::JSON::toString(settings));
        const auto statusFile = directory.getChildFile("preset-only-status.json");
        SessionAuthoring author;
        const bool started = configured && author.start(setup, statusFile, executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        bool selected = false;
        if (started && draft)
        {
            ShowWindow(presetHost.parent, SW_SHOWNOACTIVATE);
            draft->engine.master.gainDb = -18;
            const auto apply = draft->save.getBounds(), preset = draft->savePreset.getBounds();
            check("live Save and Apply have separate visible header targets",
                draft->save.isShowing() && draft->savePreset.isShowing()
                && draft->save.getButtonText() == juce::String::fromUTF8("应用修改")
                && draft->savePreset.getButtonText() == juce::String::fromUTF8("存为预设")
                && draft->getLocalBounds().contains(apply) && draft->getLocalBounds().contains(preset)
                && draft->rackMenu.getRight() < preset.getX() && preset.getRight() < apply.getX());
            draft->savePreset.onClick();
            selected = true;
        }
        const bool saved = selected && author.service() && author.terminal() && author.exitCode() == 0;
        const auto receipt = juce::JSON::parse(statusFile);
        const auto document = juce::JSON::parse(directory.getChildFile("preset-only.aura"));
        check("actual rack header saves the edited preset and distinguishes it from live Apply", saved
            && receipt["reason"].toString() == "preset-saved" && bool(receipt["sessionSnapshotSaved"])
            && double(document["master"]["gainDb"]) == -18 && GetWindow(presetHost.slot, GW_CHILD) == nullptr);
        if (started && !author.terminal()) { author.requestCancel(); author.service(); }
    }
    {
        RouteProcess owner;
        check("production authoring starts in guarded separate process", owner.launchAuthoring(executable,
            config("cancel", description), directory.getChildFile("cancel-status.json"), 12000, 1500, true));
        auto observed = owner.snapshot(); const auto end = GetTickCount64() + 15000;
        while (observed.phase == RouteProcess::Phase::starting && GetTickCount64() < end)
        { pump(); observed = owner.poll(); }
        uint64_t handle = 0;
        const auto surface = observed.routeStatus["surface"];
        const bool parsed = nativeUnsigned(surface["hwnd"], handle) && handle <= UINTPTR_MAX;
        const auto child = parsed ? reinterpret_cast<HWND>(static_cast<uintptr_t>(handle)) : nullptr;
        DWORD pid = 0; if (child) GetWindowThreadProcessId(child, &pid);
        check("surface binds exact child PID and host nonce", parsed && pid == observed.processId
            && pid != GetCurrentProcessId() && GetParent(child) == host.slot
            && surface["nonce"].toString() == description["nonce"].toString());
        check("actual native child stays hidden without visible top level", child && (GetWindowLongPtrW(child, GWL_STYLE) & WS_CHILD)
            && !IsWindowVisible(child) && !childHasVisibleTopLevel(observed.processId));
        check("native child DPI agrees with its host", child
            && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(child), GetWindowDpiAwarenessContext(host.slot)));
        SetWindowPos(host.slot, nullptr, 0, 0, 1180, 790, SWP_NOZORDER | SWP_NOACTIVATE);
        RECT childRect{}; const auto resizeEnd = GetTickCount64() + 2000;
        do { pump(); observed = owner.poll(); if (child) GetClientRect(child, &childRect); }
        while ((childRect.right != 1180 || childRect.bottom != 790) && GetTickCount64() < resizeEnd);
        childWidth = int(childRect.right); childHeight = int(childRect.bottom); hostDpi = int(GetDpiForWindow(host.slot));
        check("child resizes itself to host physical pixels", childRect.right == 1180 && childRect.bottom == 790);
        owner.requestStop(); const auto stopEnd = GetTickCount64() + 4000;
        do { pump(); observed = owner.poll(); } while (!observed.cleanupComplete && GetTickCount64() < stopEnd);
        check("cancel exits normally and completes owned Job cleanup", observed.cleanupComplete && !observed.cleanupPending
            && !observed.forced && !observed.winError && observed.exitCodeValid && observed.exitCode == 0
            && !bool(observed.routeStatus["sessionSnapshotSaved"]));
        // SessionSnapshot intentionally reserves CREATE_NEW before editing.
        // Cancel must leave that reservation empty, never serialize a session.
        check("cancel removes native child and never writes reserved snapshot", !IsWindow(child)
            && directory.getChildFile("cancel.aura").existsAsFile()
            && directory.getChildFile("cancel.aura").getSize() == 0);
    }
    {
        SessionAuthoring author;
        check("actual local authoring save opens hidden native child", author.start(config("save", description),
            directory.getChildFile("save-status.json"), executable));
        if (!author.terminal())
        {
            AuthoringEmbedTestAccess::save(author);
            const auto end = GetTickCount64() + 3000;
            do { author.service(); pump(); } while (!author.terminal() && GetTickCount64() < end);
        }
        const auto saved = juce::JSON::parse(directory.getChildFile("save-status.json"));
        check("real save and peer teardown finish without separate window", author.terminal() && author.exitCode() == 0
            && bool(saved["sessionSnapshotSaved"]) && directory.getChildFile("save.aura").existsAsFile()
            && GetWindow(host.slot, GW_CHILD) == nullptr && !IsWindowVisible(host.parent));
    }
    {
        SessionAuthoring author;
        const auto statusFile = directory.getChildFile("repair-save-status.json");
        const bool started = author.start(config("repair-save", description), statusFile, executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        check("recoverable invalid tuning starts in actual embedded authoring service", started && draft);
        if (started && draft)
        {
            draft->mutateGraph([&] { draft->engine.lanes[0]->slots.push_back(draft->library.builtin("spectral-resonance")); });
            auto* processor = draft->engine.lanes[0]->slots[0]->processor.get();
            draft->editSlot(0, 0);
            auto* native = processor->getActiveEditor();
            std::function<juce::Component*(juce::Component&, const juce::String&)> find = [&](auto& parent, const auto& id) -> juce::Component* {
                if (parent.getComponentID() == id) return &parent;
                for (auto* child : parent.getChildren()) if (auto* result = find(*child, id)) return result;
                return nullptr;
            };
            auto* low = native ? dynamic_cast<juce::Slider*>(find(*native, "lowHz")) : nullptr;
            auto* high = native ? dynamic_cast<juce::Slider*>(find(*native, "highHz")) : nullptr;
            if (low && high)
            { low->setValue(2000, juce::sendNotificationSync); high->setValue(1000, juce::sendNotificationSync); }
            AuthoringEmbedTestAccess::save(author);
            const auto heartbeatEnd = GetTickCount64() + 350;
            while (GetTickCount64() < heartbeatEnd && !author.terminal()) { author.service(); pump(); }
            const auto retained = juce::JSON::parse(statusFile);
            check("invalid actual Save preserves live service child and editing heartbeat without export", low && high && !author.terminal()
                && AuthoringEmbedTestAccess::view(author) == draft && processor->getActiveEditor() == native
                && retained["phase"].toString() == "editing" && GetWindow(host.slot, GW_CHILD) != nullptr
                && directory.getChildFile("repair-save.aura").getSize() == 0);
            if (!author.terminal() && low && high)
            {
                low->setValue(500, juce::sendNotificationSync); AuthoringEmbedTestAccess::save(author);
                const auto end = GetTickCount64() + 3000;
                do { author.service(); pump(); } while (!author.terminal() && GetTickCount64() < end);
            }
            else if (!author.terminal()) { author.requestCancel(); author.service(); }
            const auto saved = juce::JSON::parse(statusFile);
            check("corrected actual Save completes original authoring export and native teardown", author.terminal() && author.exitCode() == 0
                && bool(saved["sessionSnapshotSaved"]) && directory.getChildFile("repair-save.aura").getSize() > 0
                && GetWindow(host.slot, GW_CHILD) == nullptr);
        }
    }
    {
        bool destroyed = false, peerClosedBeforeUnload = false, editorClosedBeforeUnload = false;
        SessionAuthoring author;
        const bool started = author.start(config("peer-order", description), directory.getChildFile("peer-order-status.json"), executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        const auto child = draft && draft->getPeer() ? static_cast<HWND>(draft->getPeer()->getNativeHandle()) : nullptr;
        check("teardown probe owns actual hidden embedded peer", started && child && IsWindow(child) && GetParent(child) == host.slot);
        if (started && draft && child)
        {
            auto slot = draft->library.builtin("Trim");
            slot->processor = std::make_unique<PeerTeardownFixture>([&](bool editorGone)
            {
                destroyed = true; peerClosedBeforeUnload = !IsWindow(child); editorClosedBeforeUnload = editorGone;
                // A vendor can pump messages while its processor/DLL unloads.
                // Observe the lifetime boundary without sending paint to a
                // partially destroyed object in the unpatched baseline.
                if (peerClosedBeforeUnload) pump();
            });
            draft->engine.lanes[0]->slots.push_back(std::move(slot)); draft->rebuild();
            auto* processor = draft->engine.lanes[0]->slots[0]->processor.get(); draft->editSlot(0, 0);
            check("teardown probe opens real processor editor in embedded cabinet", processor->getActiveEditor() != nullptr);
            author.requestCancel(); author.service();
            check("embedded peer and editor close before processor unload pumps messages", destroyed && peerClosedBeforeUnload && editorClosedBeforeUnload);
            check("teardown probe preserves normal cancel and the foreign parent slot", author.terminal() && author.exitCode() == 0
                && IsWindow(host.slot) && GetWindow(host.slot, GW_CHILD) == nullptr
                && juce::JSON::parse(directory.getChildFile("peer-order-status.json"))["reason"].toString() == "session-cancelled");
        }
    }
    {
        SessionAuthoring author;
        const auto statusFile = directory.getChildFile("picker-cancel-status.json");
        const bool started = author.start(config("picker-cancel", description), statusFile, executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        check("passive picker cancellation starts an actual hidden authoring service", started && draft
            && !IsWindowVisible(host.parent) && !childHasVisibleTopLevel(GetCurrentProcessId()));
        if (started && draft)
        {
            const auto before = juce::JSON::toString(draft->engine.session());
            draft->showAddMenu(0);
            check("actual machine picker makes the authoring service busy", draft->authoringBusy()
                && juce::JSON::toString(draft->engine.session()) == before);
            const auto editing = juce::JSON::parse(statusFile);
            const auto eventName = editing["stopEvent"].toString();
            HANDLE stop = eventName.isNotEmpty() ? OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName.toWideCharPointer()) : nullptr;
            const bool signalled = stop && SetEvent(stop);
            if (stop) CloseHandle(stop);
            check("real owned stop event accepts cancellation while picker is open", signalled);
            const bool completed = author.service();
            const auto cancelled = juce::JSON::parse(statusFile);
            check("stop event closes passive picker and completes service without forced exit", completed && author.terminal()
                && author.exitCode() == 0 && cancelled["phase"].toString() == "stopped"
                && cancelled["reason"].toString() == "session-cancelled" && !bool(cancelled["sessionSnapshotSaved"]));
            check("picker cancellation tears down hidden peer and leaves reserved snapshot empty", GetWindow(host.slot, GW_CHILD) == nullptr
                && directory.getChildFile("picker-cancel.aura").existsAsFile()
                && directory.getChildFile("picker-cancel.aura").getSize() == 0
                && !IsWindowVisible(host.parent) && !childHasVisibleTopLevel(GetCurrentProcessId()));
        }
    }
    for(bool consentBeforeStop:{false,true})
    {
        const auto roomDescription=host.description();const auto nonce=roomDescription["nonce"].toString();
        const auto property="AuraCabinetHost-"+nonce;SetPropW(host.slot,property.toWideCharPointer(),reinterpret_cast<HANDLE>(uintptr_t(1)));
        {
            SessionAuthoring author;const auto name=consentBeforeStop?"room-consent-stop":"room-stop";
            const auto statusFile=directory.getChildFile(juce::String(name)+"-status.json");
            const bool started=author.start(config(name,roomDescription),statusFile,executable);auto* draft=AuthoringEmbedTestAccess::view(author);
            const auto before=draft?juce::JSON::toString(draft->engine.session()):juce::String();
            RoomSceneDesigner* room=nullptr;
            if(started && draft)
            {
                draft->showAddMenu(0);MachinePicker* picker=nullptr;
                for(auto* child:draft->getChildren())if(auto* candidate=dynamic_cast<MachinePicker*>(child)){picker=candidate;break;}
                bool found=false;
                if(picker)for(int row=0;row<picker->getNumRows();++row)
                {picker->list.selectRow(row);const auto* choice=picker->selectedChoice();if(choice && choice->builtin=="matrix-ir"){found=true;break;}}
                if(found)picker->add.triggerClick();
                auto end=GetTickCount64()+2000;juce::Component* menu=nullptr;
                do{pump();menu=juce::Component::getCurrentlyModalComponent();}while(!menu && GetTickCount64()<end);
                if(menu && menu->getName()=="menu")menu->exitModalState(4);
                end=GetTickCount64()+2000;
                do{pump();for(auto* child:draft->getChildren())if(auto* candidate=dynamic_cast<RoomSceneDesigner*>(child)){room=candidate;break;}}
                while(!room && GetTickCount64()<end);
            }
            check("owned Room stop fixture opens the actual room through machine and IR menus",started && draft && room && !room->isApplying());
            if(consentBeforeStop && room)
            {
                const auto view="AuraCabinetView-"+nonce;
                SetPropW(host.slot,view.toWideCharPointer(),reinterpret_cast<HANDLE>((uintptr_t(891)<<2)|2));
                const auto end=GetTickCount64()+2000;juce::Component* modal=nullptr;
                do{author.service();pump();modal=juce::Component::getCurrentlyModalComponent();}while(!modal && GetTickCount64()<end);
                check("owned Room stop fixture reaches a real navigation confirmation",modal && modal->getName()==juce::String::fromUTF8("房间草稿尚未应用"));
            }
            const auto editing=juce::JSON::parse(statusFile);const auto eventName=editing["stopEvent"].toString();
            HANDLE stop=eventName.isNotEmpty()?OpenEventW(EVENT_MODIFY_STATE,FALSE,eventName.toWideCharPointer()):nullptr;
            const bool signalled=stop && SetEvent(stop);if(stop)CloseHandle(stop);
            const bool soundRetained=draft && juce::JSON::toString(draft->engine.session())==before;
            const bool completed=signalled && author.service();const auto terminal=juce::JSON::parse(statusFile);
            check("owned Room stop event completes without waiting for manual draft cancellation",room && soundRetained && completed && author.terminal()
                && author.exitCode()==0 && terminal["reason"].toString()=="session-cancelled" && !bool(terminal["sessionSnapshotSaved"]));
            check("owned Room stop leaves the snapshot empty and removes its peer and consent",completed && GetWindow(host.slot,GW_CHILD)==nullptr
                && directory.getChildFile(juce::String(name)+".aura").getSize()==0 && !juce::Component::getCurrentlyModalComponent());
        }
        RemovePropW(host.slot,property.toWideCharPointer());
    }
    enum class EffectEntry { discardStarter, discardLibrary, applyStarter };
    for (const auto entry : {EffectEntry::discardStarter, EffectEntry::discardLibrary, EffectEntry::applyStarter})
    {
        const bool chooseStarter = entry != EffectEntry::discardLibrary;
        const bool applyStarter = entry == EffectEntry::applyStarter;
        juce::Component outer; outer.setSize(1100, 760); outer.addToDesktop(0); outer.setVisible(true);
        NativeAuthoringHost slot;
        const bool bound = slot.create(outer);
        slot.place(outer, {0, 0, 1100, 760}); slot.show();
        const auto* name = applyStarter ? "live-starter-apply" : chooseStarter ? "live-starter-choice" : "live-library-choice";
        const auto setup = config(name, slot.description());
        const auto source = directory.getChildFile(juce::String(name) + "-input.aura");
        ProcessGraph graph;
        const auto direct = graph.setRoutingConnections({{"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}});
        const auto original = juce::JSON::toString(graph.session());
        auto settings = juce::JSON::parse(setup);
        auto* fields = settings.getDynamicObject();
        fields->setProperty("liveDraft", true);
        fields->setProperty("session", source.getFullPathName());
        if (chooseStarter) fields->setProperty("initialStarterEffect", "Warmth");
        const auto status = directory.getChildFile(juce::String(name) + "-status.json");
        const auto output = directory.getChildFile(juce::String(name) + ".aura");
        SessionAuthoring author;
        const bool started = bound && direct.isEmpty() && source.replaceWithText(original)
            && setup.replaceWithText(juce::JSON::toString(settings)) && author.start(setup, status, executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        const bool emptyBefore = started && draft && draft->engine.master.slots.empty() && output.getSize() == 0;
        const auto token = emptyBefore ? slot.requestView(true, true) : 0;
        bool accepted = false;
        const auto deadline = GetTickCount64() + 2000;
        while (token && !slot.reportedViewResult(token, accepted) && GetTickCount64() < deadline)
        { author.service(); pump(); }
        if (!chooseStarter)
        {
            MachinePicker* picker = nullptr;
            if (draft) for (auto* child : draft->getChildren())
                if (auto* found = dynamic_cast<MachinePicker*>(child)) { picker = found; break; }
            const auto* common = picker ? picker->findChildWithID("machinePickerBrowseAll") : nullptr;
            const bool full = picker && picker->isShowing() && picker->currentGroup() == MachinePicker::Group::all
                && picker->getNumRows() > 5 && picker->search.isShowing() && common && common->isVisible();
            check("live Browse All opens the full searchable catalog directly and can return to common effects",
                token && accepted && full && draft->screenshot(directory.getChildFile("live-library-entry.png")).isEmpty());
            MachinePicker::Choice selected;
            bool linearEqFound = false, draftCaption = false, correctDraft = false, shortDraft = false, minimum = false;
            if (full)
            {
                picker->search.setText(juce::String::fromUTF8("线性相位 拖点"), false);
                picker->search.onTextChange();
                for (int row = 0; row < picker->getNumRows(); ++row)
                {
                    picker->list.selectRow(row);
                    if (const auto* choice = picker->selectedChoice(); choice && choice->builtin == "__curve_minimum__")
                    {
                        // The catalog now resolves phase at activation, not in
                        // the row id. Observe the same selection as a click,
                        // leaving the draft available for a real cancellation.
                        juce::ScopedValueSetter observe(picker->onChoose,
                            std::function<void(MachinePicker::Choice)>([&](MachinePicker::Choice value) { selected = std::move(value); }));
                        draftCaption = picker->add.getButtonText() == juce::String::fromUTF8("添加到草稿");
                        picker->add.onClick();
                        linearEqFound = selected.builtin == "__curve_linear__";
                        correctDraft = linearEqFound && draftCaption && !selected.applyAfterInsert;
                        draft->screenshot(directory.getChildFile("live-linear-choice.png"));
                        if (auto* phase = dynamic_cast<juce::ComboBox*>(picker->findChildWithID("machinePickerEqPhase")))
                        {
                            using Phase = GraphicEqDesign::PhaseMode;
                            phase->setSelectedId(1 + int(Phase::minimumPhase), juce::sendNotificationSync);
                            picker->add.onClick();
                            minimum = selected.builtin == "__curve_minimum__" && selected.applyAfterInsert
                                && picker->add.getButtonText() == juce::String::fromUTF8("添加并应用");
                            phase->setSelectedId(1 + int(Phase::shortLinearPhase), juce::sendNotificationSync);
                            picker->add.onClick();
                            shortDraft = selected.builtin == "__curve_linear_short__" && !selected.applyAfterInsert
                                && picker->add.getButtonText() == juce::String::fromUTF8("添加到草稿");
                        }
                        break;
                    }
                }
                picker->cancel.onClick();
            }
            const auto until = GetTickCount64() + 2000;
            while (full && !author.terminal() && GetTickCount64() < until) { author.service(); pump(); }
            check("linear-phase curve search selects the full linear effect", linearEqFound);
            check("linear-phase EQ stays in the draft before applying latency", correctDraft);
            check("manual phase changes keep the minimum shortcut and short-linear draft distinct", minimum && shortDraft);
            check("cancelling a searched live library discards the draft and preserves the original route",
                linearEqFound && author.terminal() && author.exitCode() == 0 && output.getSize() == 0
                && juce::JSON::parse(status)["reason"].toString() == "session-cancelled" && source.loadFileAsString() == original);
            if (!author.terminal()) { author.requestCancel(); author.service(); }
            slot.clear(); outer.removeFromDesktop();
            continue;
        }
        const auto& inserts = draft && !draft->engine.lanes.empty()
            ? draft->engine.lanes.front()->slots : graph.master.slots;
        const auto id = inserts.empty() ? juce::String() : inserts.front()->instanceId;
        const std::vector<ProcessGraph::RouteConnection> expected{
            {"INPUT", 0, id, 0, 0}, {"INPUT", 1, id, 1, 0},
            {id, 0, "OUTPUT", 0, 0}, {id, 1, "OUTPUT", 1, 0}};
        const auto actual = draft ? draft->engine.routingConnections() : std::vector<ProcessGraph::RouteConnection>();
        check("live starter view request inserts its selected machine into the draft and opens the editor",
            token && accepted && draft->authoringMixerView() && inserts.size() == 1
            && inserts.front()->builtin == "Warmth" && inserts.front()->processor->getActiveEditor()
            && std::is_permutation(actual.begin(), actual.end(), expected.begin(), expected.end()) && !draft->engine.running);
        auto* starterResult = cases.getLast().getDynamicObject();
        starterResult->setProperty("viewAccepted", accepted);
        starterResult->setProperty("insertCount", int(inserts.size()));
        starterResult->setProperty("draftEdgeCount", int(actual.size()));
        check("choosing a live starter leaves the original graph and draft output untouched before Apply",
            emptyBefore && source.loadFileAsString() == original && output.getSize() == 0 && !author.terminal());
        if (applyStarter)
        {
            const bool available = draft && draft->save.isShowing() && draft->save.isEnabled()
                && draft->save.getButtonText() == juce::String::fromUTF8("应用并试听");
            if (available) draft->save.triggerClick();
            const auto until = GetTickCount64() + 2000;
            while (available && !author.terminal() && GetTickCount64() < until) { author.service(); pump(); }
            const auto result = juce::JSON::parse(status);
            const auto selected = juce::JSON::parse(output)["lanes"][0]["slots"][0];
            check("Apply and Listen hands the selected first effect to the live graph transaction", available && author.terminal()
                && author.exitCode() == 0 && result["reason"] == juce::var("session-saved")
                && selected["instanceId"] == juce::var(id) && source.loadFileAsString() == original);
            if (!author.terminal()) { author.requestCancel(); author.service(); }
        }
        else
        {
            author.requestCancel();
            check("cancelling a live starter draft leaves no applied scene", started && author.service()
                && author.terminal() && author.exitCode() == 0 && output.getSize() == 0);
        }
        slot.clear(); outer.removeFromDesktop();
    }
    const int navigationBegin = cases.size();
    {
        // A real focused JUCE/native peer on the runner's private desktop;
        // explicit peer key dispatch does not prove physical keyboard input.
        juce::Component outer; outer.setSize(1100,780); outer.addToDesktop(0); outer.setVisible(true);
        NativeAuthoringHost slot;
        const bool bound = slot.create(outer);
        slot.place(outer,{0,0,1100,780}); slot.show();
        const auto embed = slot.description();
        const auto handle = reinterpret_cast<HWND>(uintptr_t(embed["hwnd"].toString().getLargeIntValue()));
        const auto nonce = embed["nonce"].toString();
        SessionAuthoring author;
        const auto status = directory.getChildFile("navigation-status.json");
        const bool started = bound && author.start(config("navigation",embed),status,executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        check("navigation uses real bound local cabinet peer",started && draft && draft->getPeer());
        if (started && draft && draft->getPeer())
        {
            NavigationText text; draft->addAndMakeVisible(text); text.setBounds(16,100,180,24);
            text.setText("draft17.25",false); text.toFront(false); text.grabKeyboardFocus();
            const auto before = juce::JSON::toString(draft->engine.session());
            const auto key = [&](int page,int mods=juce::ModifierKeys::commandModifier)
            { return draft->getPeer()->handleKeyPress(juce::KeyPress('0'+page,mods,0)); };
            for (int page : {1,2,3})
            {
                text.grabKeyboardFocus();
                const bool focused = text.hasKeyboardFocus(true);
                check("workspace key starts at actual focused native field",focused);
                const bool used = focused && key(page);
                check(page==1 ? "focused cabinet Ctrl1 reaches parent workspace intent"
                    : page==2 ? "focused cabinet Ctrl2 reaches parent workspace intent"
                              : "focused cabinet Ctrl3 reaches parent workspace intent", used && slot.takeWorkspaceRequest()==page);
                check("workspace intent is consumed once and leaves current input and draft unchanged",slot.takeWorkspaceRequest()==0
                    && text.getText()=="draft17.25" && AuthoringEmbedTestAccess::view(author)==draft
                    && juce::JSON::toString(draft->engine.session())==before && !author.terminal()
                    && directory.getChildFile("navigation.aura").getSize()==0);
                if (page==1)
                {
                    slot.hide(); author.service(); slot.show();
                    check("original host parking retains same editing draft without saving",AuthoringEmbedTestAccess::view(author)==draft
                        && juce::JSON::parse(status)["phase"].toString()=="editing"
                        && directory.getChildFile("navigation.aura").getSize()==0);
                }
                else
                {
                    const auto token=slot.requestView(page==3); bool accepted=false;
                    const auto end=GetTickCount64()+2000;
                    do { author.service(); pump(); } while (!slot.reportedViewResult(token,accepted) && GetTickCount64()<end);
                    check("original view command and acknowledgement still switch same cabinet",token && accepted
                        && draft->authoringMixerView()==(page==3) && AuthoringEmbedTestAccess::view(author)==draft);
                }
            }
            const auto pickerDocument = juce::JSON::toString(draft->engine.session());
            const auto pickerRoutes = draft->engine.routingConnections();
            const auto place = [&](int width)
            {
                outer.setSize(width, 780);
                slot.place(outer, {0, 0, width, 780});
                author.service();
                pump();
            };
            place(1920);
            draft->showAddMenu(0);
            juce::Component::SafePointer<MachinePicker> resizingPicker;
            for (auto* item : draft->getChildren())
                if (auto* picker = dynamic_cast<MachinePicker*>(item)) { resizingPicker = picker; break; }
            if (resizingPicker)
            {
                resizingPicker->search.setText("Trim", false);
                resizingPicker->search.onTextChange();
                resizingPicker->list.selectRow(0);
            }
            const auto* selected = resizingPicker ? resizingPicker->selectedChoice() : nullptr;
            const auto selectedId = selected ? selected->builtin : juce::String();
            place(1040);
            const auto buttonExposed = [&](const juce::Button& button)
            {
                const auto area = draft->getLocalArea(&button, button.getLocalBounds());
                const auto* hit = draft->getComponentAt(area.getCentre());
                return draft->getLocalBounds().contains(area) && hit && (hit == &button || button.isParentOf(hit));
            };
            const auto pickerFitsHost = [&]
            {
                RECT client{}, hostClient{};
                const auto hwnd = static_cast<HWND>(draft->getPeer()->getNativeHandle());
                return GetClientRect(hwnd, &client) && GetClientRect(handle, &hostClient)
                    && client.right == hostClient.right && client.bottom == hostClient.bottom
                    && resizingPicker && resizingPicker->getWidth() == draft->getWidth()
                    && buttonExposed(resizingPicker->cancel) && buttonExposed(resizingPicker->add);
            };
            check("native host shrink keeps both chooser actions within the active layer",
                draft->authoringBusy() && pickerFitsHost());
            place(1920);
            check("native host resize retains chooser filter selection and exact draft",
                pickerFitsHost() && resizingPicker->search.getText() == "Trim"
                && selectedId.isNotEmpty() && resizingPicker->selectedChoice()
                && resizingPicker->selectedChoice()->builtin == selectedId
                && juce::JSON::toString(draft->engine.session()) == pickerDocument
                && draft->engine.routingConnections() == pickerRoutes);
            if (resizingPicker) resizingPicker->cancel.triggerClick();
            pump();
            if (draft->authoringBusy()) draft->dismissPassivePickerForCancel();
            place(1100);
            for (bool mixer : {false,true})
            {
                draft->showAddMenu(0); const bool pickerOpened = draft->authoringBusy();
                const auto token = slot.requestView(mixer); bool accepted = false;
                const auto end = GetTickCount64()+2000;
                do { author.service(); pump(); }
                while ((!slot.reportedViewResult(token,accepted) || !accepted || draft->authoringBusy()) && GetTickCount64()<end);
                check(mixer ? "bound host Mixer request closes passive picker and acknowledges its original token"
                            : "bound host NODE request closes passive picker and acknowledges its original token",
                    pickerOpened && token && accepted && !draft->authoringBusy() && draft->authoringMixerView()==mixer);
                // Baseline cleanup only; do not call a real chooser or leave a
                // failed request blocking the following original focus checks.
                if (draft->authoringBusy())
                {
                    draft->dismissPassivePickerForCancel();
                    const auto cleanupEnd=GetTickCount64()+2000;
                    do { author.service(); pump(); } while (!slot.reportedViewResult(token,accepted) && GetTickCount64()<cleanupEnd);
                }
            }
            check("bound picker navigation changes no sound draft and never exports its reserved snapshot",
                juce::JSON::toString(draft->engine.session())==pickerDocument && draft->engine.routingConnections()==pickerRoutes
                && directory.getChildFile("navigation.aura").getSize()==0 && !draft->engine.running && !draft->engine.device);
            const auto surface = juce::JSON::parse(status)["surface"];
            check("shortcut consumer revalidates actual peer PID and parent binding",slot.accepts(surface,GetCurrentProcessId())
                && !slot.accepts(surface,GetCurrentProcessId()+1));
            text.grabKeyboardFocus(); key(2);
            const auto child = static_cast<HWND>(draft->getPeer()->getNativeHandle());
            const auto originalParent = GetParent(child);
            SetParent(child,static_cast<HWND>(outer.getPeer()->getNativeHandle()));
            const auto staleIntent = slot.takeWorkspaceRequest();
            const bool staleRejected = !slot.accepts(surface,GetCurrentProcessId());
            SetParent(child,originalParent);
            check("peer unbound after posting cannot pass current consumer admission",staleIntent==2 && staleRejected
                && slot.accepts(surface,GetCurrentProcessId()) && slot.takeWorkspaceRequest()==0);
            text.consume=true; text.grabKeyboardFocus();
            check("focused field consumed key cannot reach workspace navigation",key(1) && slot.takeWorkspaceRequest()==0);
            text.consume=false; key(3,juce::ModifierKeys::commandModifier|juce::ModifierKeys::shiftModifier);
            check("extra modifiers do not request workspace navigation",slot.takeWorkspaceRequest()==0);
            bool usedWhileBusy=false;
            draft->mutateGraph([&] { text.grabKeyboardFocus(); usedWhileBusy=key(2); });
            check("owned cabinet activity cannot post workspace intent",!usedWhileBusy && slot.takeWorkspaceRequest()==0);
            SetPropW(handle,("AuraCabinetNavigate-"+nonce).toWideCharPointer(),reinterpret_cast<HANDLE>(uintptr_t(4)));
            check("invalid workspace payload is drained without an action",slot.takeWorkspaceRequest()==0 && slot.takeWorkspaceRequest()==0);
            RemovePropW(handle,("AuraCabinetHost-"+nonce).toWideCharPointer()); text.grabKeyboardFocus();
            key(1);
            check("lost host nonce binding cannot receive workspace intent",!GetPropW(handle,("AuraCabinetNavigate-"+nonce).toWideCharPointer()));
            SetPropW(handle,("AuraCabinetHost-"+nonce).toWideCharPointer(),reinterpret_cast<HANDLE>(uintptr_t(1)));
            draft->mutateGraph([&] { auto machine=draft->library.builtin("Trim"); machine->processor=std::make_unique<NavigationProcessor>(); draft->engine.lanes[0]->slots.push_back(std::move(machine)); });
            auto* processor=draft->engine.lanes[0]->slots[0]->processor.get(); draft->editSlot(0,0);
            auto* editor=dynamic_cast<NavigationGeneric*>(processor->getActiveEditor());
            if (editor) { editor->text.setText("plugin draft",false); editor->text.grabKeyboardFocus(); }
            const bool foreignFocused=editor && editor->text.hasKeyboardFocus(true);
            const bool usedForeign=foreignFocused && key(3);
            check("Generic plugin text retains unconsumed navigation keys",foreignFocused && !usedForeign
                && slot.takeWorkspaceRequest()==0 && editor->text.getText()=="plugin draft");
            text.toFront(false); text.grabKeyboardFocus();
            const auto native=CreateWindowExW(0,L"STATIC",L"native plugin input",WS_CHILD|WS_VISIBLE,0,0,20,20,
                static_cast<HWND>(draft->getPeer()->getNativeHandle()),nullptr,GetModuleHandleW(nullptr),nullptr);
            if (native) SetFocus(native);
            key(2);
            check("native plugin child focus cannot be hijacked by cabinet navigation",native && GetFocus()==native && slot.takeWorkspaceRequest()==0);
            if (native) DestroyWindow(native);
            author.requestCancel(); author.service();
            check("navigation cleanup never opens audio or exports the parked draft",author.terminal() && author.exitCode()==0
                && directory.getChildFile("navigation.aura").getSize()==0);
        }
        slot.clear(); outer.removeFromDesktop();
    }
    const int navigationCount = cases.size()-navigationBegin;
    {
        auto invalid = host.description(); invalid.getDynamicObject()->setProperty("ownerCreated", "1");
        SessionAuthoring author;
        check("wrong host creation rejected without popup fallback", !author.start(config("invalid", invalid),
            directory.getChildFile("invalid-status.json"), executable) && author.terminal() && author.exitCode() != 0
            && GetWindow(host.slot, GW_CHILD) == nullptr);
    }
    auto* result = new juce::DynamicObject(); result->setProperty("cases", cases); result->setProperty("failed", failed);
    result->setProperty("childWidth", childWidth); result->setProperty("childHeight", childHeight);
    result->setProperty("hostDpi", hostDpi);
    result->setProperty("navigationCaseBegin",navigationBegin); result->setProperty("navigationCaseCount",navigationCount);
    result->setProperty("audioStarted", false); result->setProperty("visibleParentCreated", true);
    result->setProperty("scope", "Production cross-process embedding/cancel/resize; local real native peer/focus/key dispatch, view acknowledgement, draft parking and foreign input rejection. No physical-key, imported plugin GUI, audio or human interaction qualification.");
    return juce::var(result);
}
juce::var runStoppedDraftApplyTests(const juce::File& executable, const juce::File& directory)
{
    directory.createDirectory(); juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    Engine seed; PluginLibrary library;
    seed.lanes[0]->slots.push_back(library.builtin("Trim"));
    seed.lanes[0]->slots.push_back(library.builtin("Warmth"));
    seed.master.gainDb = -9.f; seed.sourceGainDb = -2.f;
    const auto source = directory.getChildFile("original.aura");
    const auto document = seed.session();
    const bool written = source.replaceWithText(juce::JSON::toString(document));
    const auto original = source.loadFileAsString();
    juce::MemoryBlock originalBytes; const bool originalRead = source.loadFileAsData(originalBytes);
    const auto originalUnchanged = [&]
    { juce::MemoryBlock bytes; return originalRead && source.loadFileAsData(bytes) && bytes == originalBytes; };
    std::vector<juce::MemoryBlock> originalStates;
    for (const auto& slot : seed.lanes[0]->slots)
    { juce::MemoryBlock state; slot->processor->getStateInformation(state); originalStates.push_back(std::move(state)); }
    check("apply fixture owns a stopped two-machine source and no audio device", written && document.isObject()
        && !seed.device && !seed.running && !original.isEmpty());
    const auto configure = [&](const juce::File& folder, const juce::var& embed)
    {
        folder.createDirectory(); auto* object = new juce::DynamicObject(); object->setProperty("schema", 1);
        object->setProperty("session", source.getFullPathName()); object->setProperty("embeddedHost", embed);
        object->setProperty("snapshot", folder.getChildFile("authored-session.aura").getFullPathName());
        const auto config = folder.getChildFile("authoring.json"); config.replaceWithText(juce::JSON::toString(juce::var(object))); return config;
    };
    const auto waitFor = [&](const std::function<bool()>& done, const std::function<void()>& service, DWORD budget = 4000)
    {
        const auto end = GetTickCount64() + budget;
        do { service(); pump(); } while (!done() && GetTickCount64() < end);
        return done();
    };
    {
        // The browse case crosses the real authoring process/Job boundary.
        SystemControlView view(false, false, false); view.stopTimer(); view.setSize(1040, 720);
        view.addToDesktop(0); view.setVisible(true); view.session = source;
        view.authoringDirectory = directory.getChildFile("browse-process");
        const bool host = view.authoringHost.create(view);
        view.authoringHost.place(view, {0, 76, 1040, 560}); view.authoringHost.hide();
        const bool launched = host && view.authoring.launchAuthoring(executable,
            configure(view.authoringDirectory, view.authoringHost.description()),
            view.authoringDirectory.getChildFile("status.json"), 12000, 5000, true);
        view.authored = view.authoring.snapshot(); view.authoringOutcomeHandled = false;
        view.embeddedCabinet = launched; view.authoringVisible = false;
        const bool admitted = launched && waitFor([&] { return view.surfaceAccepted || view.authoring.terminal(); },
            [&] { view.timerCallback(); }, 15000) && view.surfaceAccepted;
        view.updateControls();
        check("browsed rack exposes Apply through the actual admitted separate child", admitted && view.ownsAuthoring()
            && view.authored.processId != GetCurrentProcessId() && view.firstStartAction.isVisible()
            && view.firstStartAction.getButtonText().contains(juce::String::fromUTF8("应用机柜设置")) && !view.start.isEnabled());
        check("System Apply is visible at the minimum main size", view.screenshot(directory.getChildFile("apply-system-before-1040.png")).isEmpty());
        const auto binding = view.authoringHost.description();
        const auto slot = reinterpret_cast<HWND>(uintptr_t(binding["hwnd"].toString().getLargeIntValue()));
        if (admitted) view.firstStartAction.onClick();
        bool stayedSystem = admitted && !view.authoringVisible && view.workspace == SystemControlView::Workspace::system;
        bool slotStayedHidden = slot && IsWindow(slot) && !IsWindowVisible(slot);
        check("ordinary parked Apply immediately keeps the System body visible and its native editor hidden",
            stayedSystem && slotStayedHidden && view.programmeReadout.isShowing() && view.sessionButton.isShowing()
            && !view.start.isEnabled() && !view.firstStartAction.isEnabled());
        const bool completed = admitted && waitFor([&] { return view.authoringOutcomeHandled && !view.ownsAuthoring(); },
            [&]
            {
                view.timerCallback();
                stayedSystem &= !view.authoringVisible && view.workspace == SystemControlView::Workspace::system;
                if (slot && IsWindow(slot) && GetPropW(slot, ("AuraCabinetHost-" + binding["nonce"].toString()).toWideCharPointer()))
                    slotStayedHidden &= !IsWindowVisible(slot);
            }, 10000);
        check("successful separate-child Apply never re-exposes the editor slot during its observed save and cleanup",
            completed && stayedSystem && slotStayedHidden);
        const auto saved = view.authoringDirectory.getChildFile("authored-session.aura");
        Engine loaded; PluginLibrary loadedLibrary; juce::String loadError;
        const bool readBack = saved.existsAsFile() && (loadError = loaded.loadSession(juce::JSON::parse(saved), loadedLibrary)).isEmpty();
        bool machinesSame = readBack && loaded.lanes[0]->slots.size() == seed.lanes[0]->slots.size()
            && loaded.routingConnections() == seed.routingConnections();
        if (machinesSame) for (size_t i = 0; i < originalStates.size(); ++i)
        {
            const auto& slot = loaded.lanes[0]->slots[i]; juce::MemoryBlock state; slot->processor->getStateInformation(state);
            machinesSame &= state == originalStates[i] && slot->instanceId == seed.lanes[0]->slots[i]->instanceId
                && slot->builtin == seed.lanes[0]->slots[i]->builtin;
        }
        check("one System Apply completes normal child teardown and accepts its verified snapshot", completed
            && view.authored.phase == RouteProcess::Phase::stopped && view.authored.cleanupComplete && !view.authored.cleanupPending
            && !view.authored.forced && view.authored.exitCodeValid && !view.authored.exitCode
            && bool(view.authored.routeStatus["sessionSnapshotSaved"]) && view.session == saved && machinesSame
            && loaded.lanes[0]->slots.size() == 2 && loaded.master.gainDb == -9.f && loaded.sourceGainDb == -2.f);
        check("applying a browsed rack returns to System still stopped and leaves original bytes intact", completed
            && !view.embeddedCabinet && !view.authoringVisible && view.workspace == SystemControlView::Workspace::system
            && !view.ownsRoute() && !view.audioRunning() && !view.route.snapshot().processId && !view.takeoverRequested
            && originalUnchanged());
        // Closing the authoring child can release a queued endpoint scan.
        // A visible action is only meaningful after that scan has settled.
        const bool setupReady = completed && waitFor([&] { return !view.deviceQueriesPending(); },
            [&] { view.timerCallback(); });
        const auto captureError = view.screenshot(directory.getChildFile("apply-system-after-1040.png"));
        const auto guidance = view.savedDraftSetupGuidance();
        const auto* action = view.firstStartAction.isShowing() ? &view.firstStartAction : &view.inputPairPlayback;
        auto* presentation = new juce::DynamicObject();
        presentation->setProperty("notice", view.notice);
        presentation->setProperty("state", view.listeningState());
        presentation->setProperty("feedback", view.feedback.getText());
        presentation->setProperty("feedbackTitle", view.feedback.getTitle());
        presentation->setProperty("displayedAction", action->getButtonText());
        presentation->setProperty("actionShowing", action->isShowing());
        presentation->setProperty("actionEnabled", action->isEnabled());
        presentation->setProperty("powerEnabled", view.start.isEnabled());
        presentation->setProperty("deviceQueriesPending", view.deviceQueriesPending());
        presentation->setProperty("captureError", captureError);
        directory.getChildFile("apply-system-after-1040.json").replaceWithText(juce::JSON::toString(juce::var(presentation)));
        const bool offersWiring = setupReady && view.session == saved && !view.start.isEnabled()
            && view.listeningState() == juce::String::fromUTF8("机柜已保存 · 未开机")
            && guidance.action == SystemControlView::FirstStartGuidance::Action::connection
            && guidance.caption.isNotEmpty() && action->isShowing() && action->isEnabled()
            && action->getButtonText().startsWith(guidance.caption)
            && view.feedback.getTitle() == juce::String::fromUTF8("打开系统接线")
            && view.feedback.getText().startsWith(juce::String::fromUTF8("点击「") + guidance.caption + juce::String::fromUTF8("」"));
        if (offersWiring) view.feedback.onClick();
        check("after actual draft adoption the stopped status opens its available connection action",
            offersWiring && captureError.isEmpty() && view.inspection == SystemControlView::Inspection::wiring
            && !view.ownsRoute() && !view.takeoverRequested);
        if (view.ownsAuthoring())
        {
            view.authoring.requestStop(); waitFor([&] { return view.authoring.terminal(); }, [&] { view.timerCallback(); }, 7000);
        }
        view.removeFromDesktop();
    }
    const auto local = [&](const char* name, const auto& exercise)
    {
        SystemControlView view(false, false, false); view.stopTimer(); view.setSize(1040, 720);
        view.addToDesktop(0); view.setVisible(true); view.session = source;
        view.authoringDirectory = directory.getChildFile(name);
        const bool host = view.authoringHost.create(view); view.authoringHost.place(view, {0, 76, 1040, 560});
        const auto embed = view.authoringHost.description();
        const auto status = view.authoringDirectory.getChildFile("status.json");
        SessionAuthoring author;
        const bool started = host && author.start(configure(view.authoringDirectory, embed), status, executable);
        auto* draft = AuthoringEmbedTestAccess::view(author);
        check(name, started && draft && draft->getPeer());
        if (started && draft)
        {
            author.service();
            view.authored.processId = GetCurrentProcessId(); view.authored.ownerCreated = nativeProcessCreation(GetCurrentProcess());
            view.authored.phase = RouteProcess::Phase::active; view.authored.cleanupComplete = false; view.authored.cleanupPending = true;
            view.authored.routeStatus = juce::JSON::parse(status); view.embeddedCabinet = view.surfaceAccepted = true;
            view.authoringVisible = false; view.authoringHost.hide(); view.updateControls();
            exercise(view, author, *draft, embed, status);
            if (!author.terminal()) { author.requestCancel(); author.service(); }
        }
        view.authored = {}; view.embeddedCabinet = view.surfaceAccepted = view.authoringVisible = false;
        view.authoringHost.clear(); view.removeFromDesktop();
    };
    const auto find = [](auto&& self, juce::Component& root, const juce::String& id) -> juce::Component*
    {
        if (root.getComponentID() == id) return &root;
        for (auto* child : root.getChildren()) if (auto* found = self(self, *child, id)) return found;
        return nullptr;
    };
    const auto consumeResult = [](auto& view, const auto& status)
    {
        view.authored.routeStatus = juce::JSON::parse(status);
        const bool revealed = view.consumeParkedApplyResult();
        view.updateControls(); return revealed;
    };
    local("invalid-name", [&](auto& view, auto& author, auto& draft, const auto&, const auto& status)
    {
        auto* processor = draft.engine.lanes[0]->slots[0]->processor.get();
        auto* name = dynamic_cast<juce::Label*>(find(find, draft, "authoring-node-0-0-name"));
        if (name) name->showEditor();
        auto* text = name ? name->getCurrentTextEditor() : nullptr;
        if (text) text->setText(juce::String::repeatedString("x", 81), false);
        const bool posted = text && view.applyParkedDraft(); author.service();
        const bool visibleSave = consumeResult(view, status);
        author.service(); consumeResult(view, status);
        const bool retained = !author.terminal() && AuthoringEmbedTestAccess::view(author) == &draft;
        check("invalid name uses the normal Save validation and retains the same visible editor and processors", posted && visibleSave
            && retained && draft.engine.lanes[0]->slots[0]->processor.get() == processor
            && view.authoringVisible && draft.isShowing() && name->isBeingEdited() && text->getText().length() == 81
            && draft.notice.contains(juce::String::fromUTF8("名称未保存"))
            && juce::JSON::parse(status)["phase"].toString() == "editing"
            && view.authoringDirectory.getChildFile("authored-session.aura").getSize() == 0);
        check("invalid-name correction is visible in the retained machine", retained && draft.screenshot(directory.getChildFile("apply-invalid-name-1040.png")).isEmpty());
        if (!retained) return;
        if (text) text->setText("Retained machine", false);
    });
    local("numeric-write-retry", [&](auto& view, auto& author, auto& draft, const auto& embed, const auto& status)
    {
        auto* processor = draft.engine.lanes[0]->slots[0]->processor.get();
        const auto routes = draft.engine.routingConnections(); draft.editSlot(0, 0);
        auto* native = processor->getActiveEditor();
        std::function<juce::Slider*(juce::Component&)> sliderIn = [&](auto& root) -> juce::Slider*
        {
            if (auto* slider = dynamic_cast<juce::Slider*>(&root)) return slider;
            for (auto* child : root.getChildren()) if (auto* slider = sliderIn(*child)) return slider;
            return nullptr;
        };
        auto* slider = native ? sliderIn(*native) : nullptr;
        if (slider) slider->showTextBox();
        juce::TextEditor* text = nullptr;
        if (slider) for (auto* child : slider->getChildren()) if (auto* label = dynamic_cast<juce::Label*>(child)) text = label->getCurrentTextEditor();
        if (text) text->setText("-7 dB", false);
        const auto originalHandle = SessionAuthoringTestAccess::snapshotHandle(author); HANDLE restricted = INVALID_HANDLE_VALUE;
        const bool restrictedOk = DuplicateHandle(GetCurrentProcess(), originalHandle, GetCurrentProcess(), &restricted, 0, FALSE, 0) != FALSE;
        if (restrictedOk) SessionAuthoringTestAccess::exchangeSnapshotHandle(author, restricted);
        const bool posted = text && restrictedOk && view.applyParkedDraft();
        const bool sameEditorBeforeService = native && processor->getActiveEditor() == native && text && text->getText() == "-7 dB";
        author.service();
        const bool visibleSave = consumeResult(view, status);
        author.service();
        const bool retained = !author.terminal() && AuthoringEmbedTestAccess::view(author) == &draft;
        auto* parameter = retained ? dynamic_cast<juce::RangedAudioParameter*>(processor->getParameters()[0]) : nullptr;
        const auto editingStatus = juce::JSON::parse(status);
        // The parent may still observe saving after this retained child has
        // returned to editing. Its real native peer must block early return.
        view.authored.routeStatus = editingStatus.clone();
        view.authored.routeStatus.getDynamicObject()->setProperty("phase", "saving");
        view.consumeParkedApplyResult(); view.updateControls();
        check("System Apply preserves the open machine and unsubmitted numeric text until the existing Save entry", posted && visibleSave && sameEditorBeforeService);
        check("real write failure commits numeric text but retains the same editable graph and visible retry path", posted && retained
            && !view.returnRetiredAuthoringPresentation()
            && parameter && std::abs(parameter->convertFrom0to1(parameter->getValue()) + 7.f) < .00001f
            && draft.engine.lanes[0]->slots[0]->processor.get() == processor && draft.engine.routingConnections() == routes
            && view.authoringVisible && draft.isShowing() && draft.isEnabled() && !draft.authoringBusy()
            && draft.notice.contains("Session snapshot write failed: 5") && juce::JSON::parse(status)["phase"].toString() == "editing"
            && !bool(juce::JSON::parse(status)["sessionSnapshotSaved"]));
        view.authored.routeStatus = editingStatus;
        check("write failure leaves a visible repairable cabinet", retained && draft.screenshot(directory.getChildFile("apply-write-failure-1040.png")).isEmpty());
        if (restrictedOk)
        {
            const auto release = SessionAuthoringTestAccess::exchangeSnapshotHandle(author, originalHandle);
            if (release != INVALID_HANDLE_VALUE) CloseHandle(release);
        }
        if (!retained) { check("retry retains its draft before further input", false); return; }
        view.requestWorkspace(SystemControlView::Workspace::system); view.updateControls();
        const bool retry = retained && view.applyParkedDraft(); author.service();
        // Real SessionAuthoring Save above retired its actual native peer.
        // Keep this local fixture's controlled pending-cleanup observation:
        // this tests presentation/adoption separation, not Job-drain timing.
        view.authored.routeStatus = juce::JSON::parse(status);
        view.authored.phase = RouteProcess::Phase::stopping;
        const auto slot = reinterpret_cast<HWND>(uintptr_t(embed["hwnd"].toString().getLargeIntValue()));
        const bool peerRetired = author.terminal() && !AuthoringEmbedTestAccess::view(author)
            && slot && IsWindow(slot) && GetWindow(slot, GW_CHILD) == nullptr;
        view.consumeParkedApplyResult(); view.returnRetiredAuthoringPresentation(); view.updateControls();
        check("retired real peer leaves System visible while controlled cleanup remains pending and original session is not adopted", retry
            && peerRetired && !view.authoringVisible && view.workspace == SystemControlView::Workspace::system
            && !view.workspacePending && view.programmeReadout.isShowing() && view.sessionButton.isShowing()
            && view.embeddedCabinet && view.surfaceAccepted && view.authoringHost.exists()
            && view.authored.cleanupPending && !view.authored.cleanupComplete && view.ownsAuthoring()
            && !view.acceptAuthoredSession() && view.session == source && originalUnchanged()
            && !view.start.isEnabled() && !view.ownsRoute() && !view.audioRunning()
            && !view.route.snapshot().processId && !view.takeoverRequested);
        Engine loaded; PluginLibrary restoredLibrary; juce::String error;
        const auto saved = view.authoringDirectory.getChildFile("authored-session.aura");
        const bool readBack = author.terminal() && author.exitCode() == 0 && saved.getSize() > 0
            && (error = loaded.loadSession(juce::JSON::parse(saved), restoredLibrary)).isEmpty();
        auto* restored = readBack && !loaded.lanes[0]->slots.empty()
            ? dynamic_cast<juce::RangedAudioParameter*>(loaded.lanes[0]->slots[0]->processor->getParameters()[0]) : nullptr;
        check("retry writes and reloads the actual typed parameter and original routing without audio or overwrite", retry && readBack && restored
            && std::abs(restored->convertFrom0to1(restored->getValue()) + 7.f) < .00001f && loaded.routingConnections() == routes
            && loaded.lanes[0]->slots.size() == 2 && loaded.master.gainDb == -9.f && !loaded.running && !loaded.device
            && bool(juce::JSON::parse(status)["sessionSnapshotSaved"]) && originalUnchanged());
    });
    local("curve-text-consent", [&](auto& view, auto& author, auto& draft, const auto& embed, const auto& status)
    {
        bool curveSeeded = false;
        draft.mutateGraph([&]
        {
            auto curve = draft.library.builtin("graphic-eq");
            if (curve)
            {
                curve->instanceId = draft.engine.lanes[0]->slots[0]->instanceId;
                if (auto* effect = dynamic_cast<GraphicEqProcessor*>(curve->processor.get()))
                {
                    GraphicEqCurve flat; flat.points = {{20., 0.}, {1000., 0.}, {20000., 0.}};
                    std::string error; curveSeeded = effect->setCurve(flat, error);
                }
                draft.engine.lanes[0]->slots[0] = std::move(curve);
            }
        });
        draft.editSlot(0, 0);
        auto* processor = dynamic_cast<GraphicEqProcessor*>(draft.engine.lanes[0]->slots[0]->processor.get());
        auto* editor = processor ? dynamic_cast<GraphicEqEditor*>(processor->getActiveEditor()) : nullptr;
        auto* gain = editor ? dynamic_cast<juce::Slider*>(find(find, *editor, "curveGain")) : nullptr;
        if (gain) gain->showTextBox();
        juce::TextEditor* text = nullptr;
        if (gain) for (auto* child : gain->getChildren()) if (auto* label = dynamic_cast<juce::Label*>(child)) text = label->getCurrentTextEditor();
        if (text) text->setText("-3 dB", false);
        const juce::Component::SafePointer<juce::TextEditor> pendingText(text);
        const auto slot = reinterpret_cast<HWND>(uintptr_t(embed["hwnd"].toString().getLargeIntValue()));
        const auto output = view.authoringDirectory.getChildFile("authored-session.aura");
        const bool prepared = curveSeeded && processor && editor && text && !draft.hasUnappliedCurveDraft() && slot && !IsWindowVisible(slot);
        auto* setup = new juce::DynamicObject();
        setup->setProperty("curveSeeded", curveSeeded); setup->setProperty("processor", processor != nullptr);
        setup->setProperty("editor", editor != nullptr); setup->setProperty("gain", gain != nullptr); setup->setProperty("text", text != nullptr);
        setup->setProperty("initialDraft", draft.hasUnappliedCurveDraft()); setup->setProperty("hostHidden", slot && !IsWindowVisible(slot));
        directory.getChildFile("curve-input-setup.json").replaceWithText(juce::JSON::toString(juce::var(setup)));
        check("real curve editor has unsubmitted gain text before it becomes an unapplied curve", prepared);
        if (!prepared) return;
        const auto applied = processor->curve();
        const bool posted = view.applyParkedDraft(); author.service();
        check("unsubmitted curve text requests visibility without creating a hidden consent or committing the curve", posted
            && !view.authoringVisible && !IsWindowVisible(slot) && !author.terminal()
            && processor->curve() == applied && !draft.hasUnappliedCurveDraft()
            && !dynamic_cast<juce::AlertWindow*>(juce::Component::getCurrentlyModalComponent()) && output.getSize() == 0);
        const bool revealed = consumeResult(view, status);
        const bool sameEditor = processor->getActiveEditor() == editor;
        // Revealing the native peer may commit the number through focus loss.
        // The processor's applied curve must still wait for visible consent.
        const bool typedValuePreserved = pendingText ? pendingText->getText() == "-3 dB"
            : sameEditor && draft.hasUnappliedCurveDraft() && gain->getValue() == -3.0;
        author.service();
        auto* consent = dynamic_cast<juce::AlertWindow*>(juce::Component::getCurrentlyModalComponent());
        const bool visibleConsent = revealed && sameEditor && typedValuePreserved && view.authoringVisible && IsWindowVisible(slot)
            && draft.isShowing() && draft.hasUnappliedCurveDraft() && consent && consent->isShowing()
            && processor->getActiveEditor() == editor && gain->getValue() == -3.0
            && processor->curve() == applied && !author.terminal() && output.getSize() == 0;
        check("parked curve Save commits native text only after exact reveal and opens the original visible consent", visibleConsent);
        if (consent) { consent->exitModalState(0); pump(); }
        author.service(); consumeResult(view, status); author.service();
        check("continuing curve editing preserves the same processor and unapplied draft without replaying Save", visibleConsent
            && !author.terminal() && processor->getActiveEditor() == editor && draft.hasUnappliedCurveDraft()
            && processor->curve() == applied && output.getSize() == 0 && !juce::Component::getCurrentlyModalComponent()
            && !view.ownsRoute() && !view.route.snapshot().processId && originalUnchanged());
    });
    local("one-shot-guards", [&](auto& view, auto& author, auto& draft, const auto& embed, const auto& status)
    {
        int captures = 0;
        draft.mutateGraph([&] { draft.engine.lanes[0]->slots[0]->processor = std::make_unique<ApplyCaptureProbe>(captures); });
        const auto captured = captures;
        for (int i = 0; i < 100; ++i) { view.updateControls(true); author.service(); }
        const auto output = view.authoringDirectory.getChildFile("authored-session.aura");
        check("100 idle lifecycle updates do not serialize or save the parked rack", captures == captured && !author.terminal()
            && output.getSize() == 0 && !view.authoringVisible && view.firstStartAction.isVisible());
        const auto created = view.authored.ownerCreated; ++view.authored.ownerCreated;
        const bool stale = !view.applyParkedDraft() && !view.authoringVisible; view.authored.ownerCreated = created;
        check("a stale process creation identity cannot reveal or post Apply", stale && !author.terminal() && output.getSize() == 0);
        const auto handle = reinterpret_cast<HWND>(uintptr_t(embed["hwnd"].toString().getLargeIntValue()));
        const auto saveProperty = "AuraCabinetUserSave-" + embed["nonce"].toString();
        const auto hostProperty = "AuraCabinetHost-" + embed["nonce"].toString();
        RemovePropW(handle, hostProperty.toWideCharPointer());
        const bool nonceRejected = !view.authoringHost.requestUserSave(); author.service();
        SetPropW(handle, hostProperty.toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1)));
        check("a lost host nonce cannot post Apply", nonceRejected && !author.terminal() && output.getSize() == 0);
        bool posted = false, duplicate = false;
        draft.mutateGraph([&]
        {
            posted = view.applyParkedDraft(); duplicate = !view.applyParkedDraft() && !view.authoringHost.requestUserSave();
            author.service();
        });
        const bool busyRevealed = consumeResult(view, status);
        const auto afterBusy = captures; author.service();
        check("busy Save is consumed once while duplicate Apply is refused and cannot save a later edit", posted && duplicate && busyRevealed
            && !author.terminal() && AuthoringEmbedTestAccess::view(author) == &draft && draft.isShowing()
            && !GetPropW(handle, saveProperty.toWideCharPointer()) && captures == afterBusy && output.getSize() == 0);
        auto* peer = draft.getPeer(); const auto child = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
        const auto parent = child ? GetParent(child) : nullptr;
        const bool queued = view.authoringHost.requestUserSave();
        if (child) SetParent(child, static_cast<HWND>(view.getPeer()->getNativeHandle()));
        author.service();
        if (child) SetParent(child, parent);
        const auto afterStale = captures; author.service();
        check("a peer unbound after posting consumes the stale Save without a future retry", queued && child && !author.terminal()
            && !GetPropW(handle, saveProperty.toWideCharPointer()) && captures == afterStale && output.getSize() == 0);
        view.requestWorkspace(SystemControlView::Workspace::system); view.updateControls();
        const auto beforeHiddenSave = captures;
        const bool hiddenSave = view.authoringHost.requestUserSave(); author.service(); author.service();
        check("ordinary Save retains its visibility gate and cannot save a hidden parked editor", hiddenSave && !view.authoringVisible
            && !IsWindowVisible(handle) && !author.terminal() && captures == beforeHiddenSave && output.getSize() == 0
            && !GetPropW(handle, saveProperty.toWideCharPointer()));
        const auto beforeUnboundApply = captures;
        const bool unboundApply = view.applyParkedDraft();
        if (child) SetParent(child, static_cast<HWND>(view.getPeer()->getNativeHandle()));
        author.service();
        if (child) SetParent(child, parent);
        const bool rejectionRevealed = consumeResult(view, status); author.service();
        check("a consumed parked Apply with a temporarily unbound peer reports rejection without saving or leaving Apply waiting",
            unboundApply && child && rejectionRevealed && view.authoringVisible && !author.terminal()
            && captures == beforeUnboundApply && output.getSize() == 0 && !GetPropW(handle, saveProperty.toWideCharPointer()));
        view.requestWorkspace(SystemControlView::Workspace::system); view.updateControls();
        bool staleApplyPosted = false;
        draft.mutateGraph([&] { staleApplyPosted = view.applyParkedDraft(); author.service(); });
        const auto realCreated = view.authored.ownerCreated; ++view.authored.ownerCreated;
        const bool staleReplyIgnored = !view.consumeParkedApplyResult() && !view.authoringVisible;
        view.authored.ownerCreated = realCreated;
        check("a parked Apply reply for a changed process birth cannot reveal or later replay the editor", staleApplyPosted
            && staleReplyIgnored && !view.consumeParkedApplyResult() && !view.authoringVisible
            && !GetPropW(handle, saveProperty.toWideCharPointer()) && output.getSize() == 0 && !author.terminal());
        view.updateControls();
        bool settingsApplyPosted = false;
        draft.mutateGraph([&] { settingsApplyPosted = view.applyParkedDraft(); author.service(); });
        view.showSoundSettings(true);
        const bool keptSettings = !view.consumeParkedApplyResult() && view.advancedSettingsOpen && !view.authoringVisible
            && view.workspace == SystemControlView::Workspace::system;
        view.showSoundSettings(false); author.service();
        check("a later Settings view consumes a parked Apply reply without stealing the page or replaying Save", settingsApplyPosted
            && keptSettings && !view.consumeParkedApplyResult() && !view.authoringVisible && output.getSize() == 0
            && !GetPropW(handle, saveProperty.toWideCharPointer()) && !author.terminal());
        const bool stopSave = view.applyParkedDraft(); author.requestCancel(); author.service();
        check("Stop or cancel wins over an already posted Apply without a snapshot or audio", stopSave && author.terminal()
            && author.exitCode() == 0 && output.getSize() == 0 && !GetPropW(handle, saveProperty.toWideCharPointer())
            && !view.consumeParkedApplyResult() && !view.authoringVisible
            && !view.ownsRoute() && !view.route.snapshot().processId && originalUnchanged());
    });
    auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("scope", "One real authoring child/Job save and cleanup, local bound production Save validation with actual numeric fields, write failure/retry and one-shot guards. Synthetic device-free parent; no physical mouse/keyboard, audio, default-output or real-device startup proof.");
    return juce::var(result);
}
}
