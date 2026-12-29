#include "ui/SystemControlView.h"
#include "ui/NativeAuthoringHost.h"
#include "transport/GraphRequest.h"
#include "audio/ProcessGraph.h"
#include "audio/PluginLibrary.h"
#include "audio/Processors.h"
#include "OwnedButtonUiaProbe.h"
#include "LiveEditorUiaProbe.h"
#include <atomic>
#include <thread>

namespace aura {
namespace {
class NavigationWindow final : public juce::DocumentWindow {
public:
    NavigationWindow() : DocumentWindow("YourRack navigation workflow", juce::Colour(0xff171715), closeButton) {
        setUsingNativeTitleBar(true); setContentOwned(new SystemControlView(false), true);
        centreWithSize(1040, 720); setVisible(true);
    }
    void closeButtonPressed() override {}
    SystemControlView& view() { return *static_cast<SystemControlView*>(getContentComponent()); }
};
juce::Button* findButton(juce::Component& parent, const juce::String& id) {
    if (parent.getComponentID() == id) return dynamic_cast<juce::Button*>(&parent);
    for (auto* child : parent.getChildren()) if (auto* found = findButton(*child, id)) return found;
    return nullptr;
}
bool waitFor(const std::function<bool()>& done, DWORD milliseconds = 5000) {
    const auto deadline = GetTickCount64() + milliseconds; MSG message {};
    while (!done() && GetTickCount64() < deadline) {
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
        } else Sleep(2);
    }
    return done();
}
HWND nativeSlot(HWND parent) {
    HWND found = nullptr;
    EnumChildWindows(parent, [](HWND window, LPARAM data) -> BOOL {
        wchar_t type[128] {}; DWORD owner = 0; GetWindowThreadProcessId(window, &owner);
        if (owner == GetCurrentProcessId() && GetClassNameW(window, type, 128) && wcscmp(type, L"AURA Cabinet Slot") == 0)
            *reinterpret_cast<HWND*>(data) = window;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}
int reportedView(HWND slot) {
    int value = 0;
    if (slot) EnumPropsExW(slot, [](HWND, LPWSTR name, HANDLE data, ULONG_PTR result) -> int {
        if (reinterpret_cast<uintptr_t>(name) > 65535 && juce::String(name).startsWith("AuraCabinetActualView-"))
            *reinterpret_cast<int*>(result) = static_cast<int>(reinterpret_cast<uintptr_t>(data));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&value));
    return value;
}
bool captureChild(HWND window, const juce::File& output, bool& containsVisiblePixels) {
    RECT bounds {}; if (!GetClientRect(window, &bounds) || bounds.right <= 0 || bounds.bottom <= 0) return false;
    auto screen = GetDC(window); auto memory = CreateCompatibleDC(screen);
    auto bitmap = CreateCompatibleBitmap(screen, bounds.right, bounds.bottom);
    auto previous = SelectObject(memory, bitmap);
    const bool painted = PrintWindow(window, memory, PW_CLIENTONLY) != FALSE;
    SelectObject(memory, previous);
    BITMAPINFO info {}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth = bounds.right;
    info.bmiHeader.biHeight = -bounds.bottom; info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
    std::vector<unsigned char> pixels(size_t(bounds.right) * size_t(bounds.bottom) * 4);
    const bool copied = painted && GetDIBits(memory, bitmap, 0, bounds.bottom, pixels.data(), &info, DIB_RGB_COLORS) == bounds.bottom;
    DeleteObject(bitmap); DeleteDC(memory); ReleaseDC(window, screen);
    if (!copied) return false;
    for (size_t i = 4; i < pixels.size(); i += 4)
        if (pixels[i] != pixels[0] || pixels[i+1] != pixels[1] || pixels[i+2] != pixels[2])
        { containsVisiblePixels = true; break; }
    juce::Image image(juce::Image::ARGB, bounds.right, bounds.bottom, true);
    { juce::Image::BitmapData destination(image, juce::Image::BitmapData::writeOnly);
      for (int y = 0; y < bounds.bottom; ++y) for (int x = 0; x < bounds.right; ++x) {
        const auto i = (size_t(y) * size_t(bounds.right) + size_t(x)) * 4;
        destination.setPixelColour(x, y, juce::Colour(pixels[i+2], pixels[i+1], pixels[i]));
      } }
    if (auto stream = output.createOutputStream()) return juce::PNGImageFormat().writeImageToStream(image, *stream);
    return false;
}
}
juce::var runWorkspaceNativeWorkflow(const juce::File& evidence) {
    evidence.createDirectory(); juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const char* name, bool passed) {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); if (!passed) ++failed;
    };
    const auto profilePath = juce::SystemStats::getEnvironmentVariable("YOURRACK_NATIVE_PAINT_PROFILE", {});
    const bool profile = profilePath.isNotEmpty();
    const auto profileSession = evidence.getChildFile("profile-session.aura");
    const auto childProfile = evidence.getChildFile("child-profile.json"), parentProfile = evidence.getChildFile("parent-profile.json");
    struct ProfileInput {
        HANDLE handle = INVALID_HANDLE_VALUE;
        void close() { if (handle != INVALID_HANDLE_VALUE) { CloseHandle(handle); handle = INVALID_HANDLE_VALUE; } }
        ~ProfileInput() { close(); }
    } profileInput;
    if (profile) {
        const bool paths = juce::File::isAbsolutePath(profilePath) && profilePath.length() < 32768 && !profilePath.containsChar(0)
            && juce::File(profilePath) == childProfile && !childProfile.exists() && !parentProfile.exists()
            && juce::SystemStats::getEnvironmentVariable("YOURRACK_NATIVE_PAINT_WHEEL", {}) == "1";
        // Hold the verified copy against replacement/deletion until cleanup; never fall back to an empty graph.
        if (paths) profileInput.handle = CreateFileW(profileSession.getFullPathName().toWideCharPointer(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        juce::var document;
        const bool valid = paths && profileInput.handle != INVALID_HANDLE_VALUE && readGraphFile(profileSession, document) == ERROR_SUCCESS;
        check("profile requires fresh evidence-bound reports, wheel opt-in and a complete session copy", valid);
        if (!valid) {
            auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("failed", failed);
            return juce::var(result);
        }
    }
    if (!profile)
    {
        NavigationWindow fresh; auto& draft = fresh.view();
        draft.preferencesFile = evidence.getChildFile("new-rack-settings.json");
        draft.stateRoot = evidence.getChildFile("new-rack-state").getChildFile("routes");
        draft.stateRoot.createDirectory(); draft.session = {}; draft.recentSessions.clear();
        check("ordinary first launch exposes setup and a single empty rack without preloading a Trim",
            draft.prepareFirstConnection() && draft.session == juce::File{} && !draft.preferencesFile.exists()
            && draft.programmeReadout.offersFirstEffect() && draft.holdDirectOutput && !draft.ownsRoute()
            && draft.screenshot(evidence.getChildFile("native-first-launch.png")).isEmpty());
        // Pick one end in the isolated view only. Opening a new rack before
        // completing the second half of the wiring must keep the quiet start.
        const auto initialSetup = draft.start.getBounds();
        const auto initialManual = draft.deskManualPair.getBounds();
        const auto previousOutput = draft.output.getSelectedId();
        const auto outputItem = draft.output.getItemId(0);
        if (outputItem > 0) draft.output.setSelectedId(outputItem, juce::dontSendNotification);
        draft.updateControls();
        const auto freshRoot = static_cast<HWND>(fresh.getPeer()->getNativeHandle());
        const auto entryPoint = draft.workspaceMixer.getBounds().getCentre();
        const bool entryReachable = draft.workspaceMixer.isShowing() && draft.workspaceMixer.isEnabled()
            && draft.getComponentAt(entryPoint) == &draft.workspaceMixer;
        const auto openStarted = juce::Time::getMillisecondCounterHiRes();
        if (entryReachable) draft.workspaceMixer.onClick();
        const bool firstEffectPending = draft.workspacePending && draft.workspaceOpenFirstEffect;
        if (entryReachable) draft.workspaceMixer.onClick();
        check("repeated rack tab during cold open preserves the first-effect choice",
            entryReachable && firstEffectPending && draft.workspacePending && draft.workspaceOpenFirstEffect);
        check("cold navigation marks only the requested tab while the child starts",
            draft.workspaceMixer.getButtonText() == juce::String::fromUTF8("效果架…")
            && draft.workspaceMixer.getToggleState() && !draft.workspaceSystem.getToggleState()
            && !draft.workspaceNodes.getToggleState()
            && draft.workspaceSystem.getButtonText() == juce::String::fromUTF8("系统输出")
            && draft.workspaceNodes.getButtonText() == juce::String::fromUTF8("高级接线"));
        check("Effect Rack on a fresh session opens its actual rack child without starting audio",
            entryReachable && waitFor([&] { return draft.surfaceAccepted && reportedView(nativeSlot(freshRoot)) == 2; }, 18000)
            && draft.hasEditingDraft() && !draft.ownsRoute());
        checks.getReference(checks.size() - 1).getDynamicObject()->setProperty("clickToAcceptedRackMs",
            juce::Time::getMillisecondCounterHiRes() - openStarted);
        check("accepted rack clears the waiting caption and lights the active tab",
            waitFor([&] { return !draft.workspacePending && draft.workspaceMixer.getToggleState()
                && draft.workspaceMixer.getButtonText() == juce::String::fromUTF8("效果架"); }));
        const auto saved = evidence.getChildFile("existing-rack.aura");
        auto document = juce::JSON::parse(draft.authoringDirectory.getChildFile("cabinet-input.aura"));
        check("an unfinished first connection creates a quiet stereo editing session with no live route",
            (outputItem <= 0 || (draft.output.getSelectedId() == outputItem && !draft.noListeningDevicesChosen()))
            && double(document["master"]["gainDb"]) == -30.0 && !draft.ownsRoute() && !draft.takeoverRequested);
        draft.output.setSelectedId(previousOutput, juce::dontSendNotification);
        draft.updateControls();
        auto presentation = document["cabinetPresentation"];
        if (auto* settings = presentation.getDynamicObject()) settings->setProperty("mode", "node");
        const auto original = juce::JSON::toString(document);
        const bool copied = document.isObject() && presentation["mode"].toString() == "node" && saved.replaceWithText(original);
        const auto freshSlot = nativeSlot(freshRoot);
        const auto freshChild = freshSlot ? GetWindow(freshSlot, GW_CHILD) : nullptr;
        const auto childPid = draft.authored.processId;
        const auto childCreated = draft.authored.ownerCreated;
        const auto invokeIn = [&](SystemControlView& owner, HWND parent, const char* label,
                                  const juce::String& expectedVoicing = juce::String{})
        {
            const auto slot = nativeSlot(parent);
            const auto child = slot ? GetWindow(slot, GW_CHILD) : nullptr;
            const auto pid = owner.authored.processId;
            const auto created = owner.authored.ownerCreated;
            std::atomic<bool> completed{false};
            juce::var report;
            std::thread caller([&] {
                report = probeOwnedButton(child, pid, created, slot, juce::String::fromUTF8(label),
                                          UIA_ButtonControlTypeId, expectedVoicing, "搜索听感或问题");
                completed.store(true, std::memory_order_release);
            });
            const auto ready = [&] { return completed.load(std::memory_order_acquire); };
            while (!ready()) waitFor(ready, 1500);
            caller.join();
            // The Invoke pattern queues JUCE's action on the separate child.
            waitFor([] { return false; }, 180);
            auto* row = new juce::DynamicObject();
            row->setProperty("name", juce::String::fromUTF8(label));
            row->setProperty("passed", bool(report["passed"])); row->setProperty("uia", report);
            checks.add(juce::var(row)); failed += !bool(report["passed"]);
            if (expectedVoicing.isNotEmpty())
                check("the attached editor displays the chosen listening phrase", bool(report["searchMatched"]));
            return bool(report["passed"]);
        };
        const auto invoke = [&](const char* label) { return invokeIn(draft, freshRoot, label); };
        const bool openedDirectly = freshChild && childPid != GetCurrentProcessId() && childCreated && invoke("浏览全部效果");
        check("a fresh rack can open the full effects library", openedDirectly);
        const bool cancelled = openedDirectly && invoke("取消");
        check("the full library can return to the empty rack", cancelled);
        const bool chosen = cancelled && invoke("让声音更暖");
        const bool returned = chosen && invoke("收起面板") && invoke("保存并返回");
        const auto adopted = draft.authoringDirectory.getChildFile("authored-session.aura");
        const bool accepted = returned && waitFor([&] { return draft.session == adopted && !draft.hasEditingDraft(); }, 12000);
        ProcessGraph loaded; PluginLibrary library;
        const bool loadedSaved = accepted && loaded.loadSession(juce::JSON::parse(adopted), library).isEmpty();
        check("native buttons add Warmth, return and save exactly one machine while System remains stopped",
            loadedSaved && loaded.lanes[0]->slots.size() == 1 && loaded.lanes[0]->slots[0]->builtin == "Warmth"
            && loaded.routingConnections().size() == 4 && draft.workspace == SystemControlView::Workspace::system
            && !draft.ownsRoute() && !draft.route.snapshot().processId && draft.defaultLease.canClose()
            && !draft.takeoverRequested && saved.loadFileAsString() == original);
        const auto& savedReadout = draft.programmeReadout.data();
        check("the real save return displays the added effect on the stopped system page",
            accepted && draft.programmeReadout.isShowing() && savedReadout.source == ProgrammeReadout::Source::saved
            && savedReadout.rows.size() == 1 && savedReadout.rows.front().machines.size() == 1
            && savedReadout.rows.front().machines.front().name == juce::String::fromUTF8("温暖染色")
            && draft.screenshot(evidence.getChildFile("native-first-effect-saved.png")).isEmpty());
        const auto beforeEditing = adopted.loadFileAsString();
        const bool stayedOnInterface = draft.start.getBounds() == initialSetup
            && draft.deskManualPair.getBounds() == initialManual && draft.deskManualPair.isShowing()
            && !draft.output.isVisible() && !draft.source.isVisible();
        const bool readyForSetup = accepted && waitFor([&] { return !draft.deviceQueriesPending(); }, 12000);
        const bool setupKey = readyForSetup && draft.start.isShowing() && draft.start.isEnabled()
            && draft.start.getProperties()["auraButtonRole"].toString() == "wiring"
            && draft.start.getButtonText() == juce::String::fromUTF8("设置系统声音")
            && draft.getComponentAt(draft.start.getBounds().getCentre()) == &draft.start;
        check("adding the first effect before wiring keeps the quiet starting level and the same setup key",
            loadedSaved && loaded.master.gainDb.load() == -30.0f && draft.stoppedMasterGain() == -30.0f
            && draft.programmeReadout.data().title == juce::String::fromUTF8("我的效果架")
            && setupKey && !draft.firstStartAction.isVisible()
            && draft.screenshot(evidence.getChildFile("native-first-effect-ready.png")).isEmpty());
        check("the setup key and device disclosure stay in their original slots through save and discovery",
            stayedOnInterface && setupKey && draft.start.getBounds() == initialSetup
            && draft.deskManualPair.getBounds() == initialManual && draft.deskManualPair.isEnabled()
            && !draft.output.isVisible() && !draft.source.isVisible());
        const auto beforeSetup = juce::JSON::toString(draft.preferences());
        if (draft.deskManualPair.isShowing()) draft.deskManualPair.onClick();
        const auto outputBox = draft.output.getBounds();
        const bool expanded = draft.output.isShowing() && draft.source.isShowing();
        {
            const juce::ScopedValueSetter<bool> waiting(draft.endpointDeviceListChangesPending, true);
            draft.updateControls();
            check("a device scan keeps an expanded manual pair stable without enabling startup",
                expanded && !draft.start.isEnabled() && draft.start.getBounds() == initialSetup
                && !draft.deskManualPair.isEnabled() && draft.deskManualPair.getToggleState()
                && draft.output.isShowing() && draft.output.getBounds() == outputBox && !draft.ownsRoute());
        }
        draft.updateControls();
        if (draft.deskManualPair.isShowing()) draft.deskManualPair.onClick();
        check("manual choices fold back after the scan without changing the preserved sound",
            draft.start.isEnabled() && draft.start.getBounds() == initialSetup && !draft.source.isVisible()
            && !draft.output.isVisible() && juce::JSON::toString(draft.preferences()) == beforeSetup);
        if (setupKey) draft.start.onClick();
        const auto* setup = draft.systemWiring.get();
        check("first attachment uses the whole input column without waiting for a window resize",
            setup && setup->usesSelectorRow() && !setup->playback.isVisible()
            && setup->input.getX() == setup->getWidth() - setup->physical.getRight()
            && std::abs(setup->input.getWidth() - setup->physical.getWidth()) <= 1
            && setup->input.getRight() < setup->choosePreset.getX()
            && setup->choosePreset.getRight() < setup->physical.getX());
        check("the saved first effect opens setup without a start, a device change or replacing the saved rack",
            setupKey && draft.inspection == SystemControlView::Inspection::wiring && !draft.start.isEnabled()
            && draft.session == adopted && adopted.loadFileAsString() == beforeEditing
            && !draft.preparedSystemWiring && !draft.takeoverRequested && !draft.ownsRoute()
            && !draft.route.snapshot().processId && draft.defaultLease.canClose()
            && juce::JSON::toString(draft.preferences()) == beforeSetup
            && draft.screenshot(evidence.getChildFile("native-first-effect-wiring.png")).isEmpty());
        if (draft.inspection == SystemControlView::Inspection::wiring) draft.hideInspection();
        const bool directEdit = accepted && draft.programmeReadout.actionCaption() == juce::String::fromUTF8("调节效果")
            && draft.getComponentAt(draft.programmeReadout.getBounds().getCentre()) == &draft.programmeReadout;
        const auto openSavedEffect = [&] {
            const auto previous = draft.authored.processId;
            draft.programmeReadout.triggerClick();
            return waitFor([&] { return draft.surfaceAccepted && !draft.workspacePending
                && draft.hasEditingDraft() && draft.authored.processId != previous; }, 18000);
        };
        const auto stayedStopped = [&] {
            return draft.session == adopted && adopted.loadFileAsString() == beforeEditing && !draft.ownsRoute()
                && !draft.route.snapshot().processId && !draft.takeoverRequested && draft.defaultLease.canClose();
        };
        const bool cleanOpened = directEdit && openSavedEffect();
        const auto unusedSnapshot = draft.authoringDirectory.getChildFile("authored-session.aura");
        const bool cleanReturn = cleanOpened && invoke("返回系统") && waitFor([&] {
            return !draft.hasEditingDraft() && draft.authoringOutcomeHandled && !draft.workspacePending
                && draft.workspace == SystemControlView::Workspace::system;
        }, 12000);
        check("an unchanged effect inspection returns to the saved sound without a draft, a save or an audio start",
            cleanReturn && stayedStopped() && nativeSlot(freshRoot) == nullptr
            && draft.authored.routeStatus["reason"].toString() == "session-unchanged"
            && (unusedSnapshot.getSize() == 0) && draft.programmeReadout.isShowing()
            && draft.programmeReadout.actionCaption() == juce::String::fromUTF8("调节效果")
            && draft.screenshot(evidence.getChildFile("native-direct-return-unchanged.png")).isEmpty());
        const bool editorReady = cleanReturn && openSavedEffect();
        const auto editSlot = nativeSlot(freshRoot);
        const auto editChild = editSlot ? GetWindow(editSlot, GW_CHILD) : nullptr;
        const auto editPid = draft.authored.processId;
        const auto editCreated = draft.authored.ownerCreated;
        const auto sameDraft = [&] {
            return editChild && editCreated && draft.hasEditingDraft() && nativeSlot(freshRoot) == editSlot
                && GetParent(editChild) == editSlot && draft.authored.processId == editPid
                && draft.authored.ownerCreated == editCreated && stayedStopped();
        };
        const auto editDrive = [&](bool verifyOnly) {
            juce::var report;
            std::atomic<bool> completed{false};
            std::thread caller([&] {
                report = probeBuiltinEditorValue(editChild, editPid, 2.0, BuiltinProbeControl::warmthDrive, verifyOnly);
                completed.store(true, std::memory_order_release);
            });
            const auto ready = [&] { return completed.load(std::memory_order_acquire); };
            while (!ready()) waitFor(ready, 1500);
            caller.join();
            evidence.getChildFile(verifyOnly ? "warmth-drive-resumed.json" : "warmth-drive-edit.json")
                .replaceWithText(juce::JSON::toString(report));
            return bool(report["passed"]);
        };
        const bool changed = editorReady && editDrive(false);
        const bool parked = changed && invoke("返回系统") && waitFor([&] {
            return draft.workspace == SystemControlView::Workspace::system && !draft.workspacePending
                && !draft.authoringVisible && !IsWindowVisible(editSlot);
        });
        check("changing Warmth Drive returns directly to System and parks the same draft",
            parked && sameDraft() && draft.programmeReadout.isShowing()
            && draft.programmeReadout.actionCaption() == juce::String::fromUTF8("继续调音")
            && draft.screenshot(evidence.getChildFile("native-direct-effect-return.png")).isEmpty());
        if (parked) draft.programmeReadout.triggerClick();
        const bool resumed = parked && waitFor([&] { return draft.authoringVisible && !draft.workspacePending
            && IsWindowVisible(editSlot) && reportedView(editSlot) == 2; }) && sameDraft();
        const bool sameMachine = resumed && editDrive(true);
        bool visibleResume = false;
        check("Continue editing opens the changed Warmth panel directly on the same child",
            sameMachine && captureChild(editChild, evidence.getChildFile("native-warmth-resumed.png"), visibleResume));
        const auto changedSnapshot = draft.authoringDirectory.getChildFile("authored-session.aura");
        const bool savedChange = sameMachine && invoke("保存并返回") && waitFor([&] {
            return !draft.hasEditingDraft() && draft.session == changedSnapshot && draft.session != adopted;
        }, 12000);
        ProcessGraph reloaded;
        const auto* warmth = savedChange && reloaded.loadSession(juce::JSON::parse(changedSnapshot), library).isEmpty()
            && !reloaded.lanes.empty() && reloaded.lanes[0]->slots.size() == 1
            ? dynamic_cast<const Builtin*>(reloaded.lanes[0]->slots[0]->processor.get()) : nullptr;
        check("Continue editing resumes the same mixer and saving retains the changed Warmth Drive value",
            warmth && warmth->type == "Warmth" && warmth->amount->get() == 2.0f
            && adopted.loadFileAsString() == beforeEditing && !draft.ownsRoute() && draft.defaultLease.canClose());
        const auto editedFile = draft.session;
        check("a user level change keeps setup reachable and preserves the saved rack at its original level",
            warmth && waitFor([&] { return !draft.deviceQueriesPending(); }, 12000)
            && draft.setStoppedMasterGain(-37.5f) && draft.session != editedFile
            && draft.stoppedMasterGain() == -37.5f && double(juce::JSON::parse(editedFile)["master"]["gainDb"]) == -30.0
            && draft.start.isEnabled() && draft.firstPowerOpensWiring() && !draft.ownsRoute());
        draft.requestClose();
        check("the new rack draft closes through the normal owner path", waitFor([&] { return draft.canClose(); }, 12000));
        NavigationWindow editing; auto& existing = editing.view();
        existing.preferencesFile = evidence.getChildFile("existing-rack-settings.json");
        existing.stateRoot = evidence.getChildFile("existing-rack-state").getChildFile("routes");
        existing.stateRoot.createDirectory(); existing.session = {}; existing.recentSessions.clear();
        if (copied) existing.selectSession(saved);
        const auto existingRoot = static_cast<HWND>(editing.getPeer()->getNativeHandle());
        if (existing.editButton.isEnabled()) existing.editButton.onClick();
        check("Edit from System opens the effects rack in the actual child without touching the saved scene",
            copied && waitFor([&] { return existing.surfaceAccepted && reportedView(nativeSlot(existingRoot)) == 2; }, 18000)
            && existing.hasEditingDraft() && !existing.ownsRoute() && saved.loadFileAsString() == original);
        existing.requestClose();
        check("existing rack closes and leaves its saved scene untouched",
            waitFor([&] { return existing.canClose(); }, 12000) && saved.loadFileAsString() == original);
        NavigationWindow home;
        auto& idle = home.view();
        idle.preferencesFile = evidence.getChildFile("listening-setup.json");
        idle.stateRoot = evidence.getChildFile("listening-state").getChildFile("routes");
        idle.stateRoot.createDirectory(); idle.session = {}; idle.recentSessions.clear();
        const auto host = static_cast<HWND>(home.getPeer()->getNativeHandle());
        const auto noStream = [&] {
            return !idle.ownsRoute() && !idle.route.snapshot().processId && !idle.takeoverRequested && idle.defaultLease.canClose();
        };
        const auto callout = []() -> juce::Component* {
            if (auto* box = juce::Component::getCurrentlyModalComponent())
                return box->findChildWithID("listening-start");
            return nullptr;
        };
        const bool ready = idle.prepareFirstConnection() && waitFor([&] {
            return !idle.deviceQueriesPending() && idle.canSearchStoppedRack();
        }, 12000);
        const auto before = juce::JSON::toString(idle.preferences());
        const bool opened = ready && idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0})
            && waitFor([&] { return callout() != nullptr; });
        auto* cancel = opened ? findButton(*callout(), "listening-start-cancel") : nullptr;
        if (cancel) cancel->triggerClick();
        check("Ctrl+F before wiring can be cancelled without opening a draft or changing setup",
            cancel && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); })
            && noStream() && !idle.ownsAuthoring() && idle.session == juce::File{}
            && juce::JSON::toString(idle.preferences()) == before);
        auto* key = findButton(idle.programmeReadout, "programme-find");
        const bool reachable = key && key->isShowing() && key->isEnabled()
            && idle.getComponentAt(idle.getLocalPoint(key, key->getLocalBounds().getCentre())) == key;
        if (reachable) key->triggerClick();
        auto* panel = reachable && waitFor([&] { return callout() != nullptr; }) ? callout() : nullptr;
        auto* query = panel ? dynamic_cast<juce::TextEditor*>(panel->findChildWithID("listening-start-query")) : nullptr;
        auto* add = panel ? findButton(*panel, "listening-start-add") : nullptr;
        const auto phrase = juce::String::fromUTF8("低音轰头");
        if (query) query->setText(phrase);
        const bool located = query && add && waitFor([&] { return add->isEnabled(); })
            && add->getButtonText().contains(juce::String::fromUTF8("草稿"));
        check("a first listening search previews the direction before creating anything",
            located && noStream() && !idle.ownsAuthoring() && idle.session == juce::File{}
            && idle.screenshot(evidence.getChildFile("native-stopped-search.png")).isEmpty());
        if (located) add->triggerClick();
        const bool editingVoice = located && waitFor([&] {
            return idle.surfaceAccepted && !idle.workspacePending && reportedView(nativeSlot(host)) == 2;
        }, 18000);
        const auto config = juce::JSON::parse(idle.authoringDirectory.getChildFile("authoring.json"));
        const auto slot = nativeSlot(host);
        const auto child = slot ? GetWindow(slot, GW_CHILD) : nullptr;
        check("the selected phrase goes to the new stopped rack with no live route",
            editingVoice && child && idle.hasEditingDraft() && noStream() && config["initialVoicing"].toString() == phrase
            && !config.hasProperty("liveDraft") && !config.hasProperty("initialStarterEffect"));
        const bool undone = editingVoice && invokeIn(idle, host, "收起面板", phrase) && invokeIn(idle, host, "撤销添加")
            && invokeIn(idle, host, "保存并返回");
        const auto output = idle.authoringDirectory.getChildFile("authored-session.aura");
        const bool returnedEmpty = undone && waitFor([&] { return idle.session == output && !idle.hasEditingDraft(); }, 12000);
        ProcessGraph clean;
        check("undo before listening restores the empty stereo path and quiet gain in the saved rack",
            returnedEmpty && noStream() && clean.loadSession(juce::JSON::parse(output), library).isEmpty()
            && clean.routingConnections().size() == 2 && clean.master.gainDb.load() == -30.f
            && clean.master.slots.empty() && std::all_of(clean.lanes.begin(), clean.lanes.end(),
                [](const auto& lane) { return lane->slots.empty(); }));
        const auto widthPhrase = juce::String::fromUTF8("声场太窄");
        const auto searchWidth = [&](bool existing) {
            if (!waitFor([&] { return !idle.deviceQueriesPending() && idle.canSearchStoppedRack(); }, 12000)) return false;
            auto* find = findButton(idle.programmeReadout, "programme-find");
            if (!find || !find->isShowing() || !find->isEnabled()
                || idle.getComponentAt(idle.getLocalPoint(find, find->getLocalBounds().getCentre())) != find) return false;
            if (existing)
            {
                if (!idle.screenshot(evidence.getChildFile("native-saved-voicing.png")).isEmpty()) return false;
                find->triggerClick();
            }
            else if (!idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0})) return false;
            if (!waitFor([&] { return callout() != nullptr; })) return false;
            auto* field = dynamic_cast<juce::TextEditor*>(callout()->findChildWithID("listening-start-query"));
            auto* action = findButton(*callout(), "listening-start-add");
            if (!field || !action) return false;
            field->setText(widthPhrase);
            if (!waitFor([&] { return action->isEnabled(); }) || !noStream() || idle.ownsAuthoring()
                || !action->getButtonText().contains(juce::String::fromUTF8(existing ? "定位推子" : "草稿"))) return false;
            if (existing && idle.screenshot(evidence.getChildFile("native-locate-voicing.png")).isNotEmpty()) return false;
            action->triggerClick();
            if (!waitFor([&] { return idle.surfaceAccepted && !idle.workspacePending && reportedView(nativeSlot(host)) == 2; }, 18000))
                return false;
            const auto settings = juce::JSON::parse(idle.authoringDirectory.getChildFile("authoring.json"));
            return noStream() && settings["initialVoicing"].toString() == widthPhrase
                && !settings.hasProperty("liveDraft") && (existing ? settings["initialSavedBuiltin"].toString() == "intuitive-voicing"
                    : !settings.hasProperty("initialSavedBuiltin"));
        };
        const auto widthValue = [&](bool verify, const char* receipt = "saved-width-read.json") {
            const auto parent = nativeSlot(host);
            const auto surface = parent ? GetWindow(parent, GW_CHILD) : nullptr;
            const auto pid = idle.authored.processId;
            if (!surface || !pid || pid == GetCurrentProcessId()) return false;
            juce::var report;
            std::atomic<bool> done{false};
            std::thread worker([&] {
                report = probeBuiltinEditorValue(surface, pid, .26, BuiltinProbeControl::stageWidth, verify);
                done.store(true, std::memory_order_release);
            });
            const auto complete = [&] { return done.load(std::memory_order_acquire); };
            while (!complete()) waitFor(complete, 1500);
            worker.join();
            evidence.getChildFile(verify ? receipt : "saved-width-set.json")
                .replaceWithText(juce::JSON::toString(report));
            return bool(report["passed"]);
        };
        const auto cleanBytes = output.loadFileAsString();
        const bool added = returnedEmpty && searchWidth(false) && widthValue(false)
            && invokeIn(idle, host, "收起面板", widthPhrase) && invokeIn(idle, host, "保存并返回");
        const auto voicedFile = idle.authoringDirectory.getChildFile("authored-session.aura");
        const bool savedVoice = added && waitFor([&] { return idle.session == voicedFile && !idle.hasEditingDraft(); }, 12000);
        check("saved direct stereo can add one voicing and edit width without replacing the original rack",
            savedVoice && idle.savedProgramme.savedVoicing() && output != voicedFile && cleanBytes == output.loadFileAsString()
            && noStream() && idle.stoppedMasterGain() == -30.0f);
        const auto voicedBytes = voicedFile.loadFileAsString();
        const bool seen = savedVoice && searchWidth(true) && widthValue(true);
        const auto unused = idle.authoringDirectory.getChildFile("authored-session.aura");
        check("saved listening search opens the existing fader at +26%, then returns without a second machine or save",
            seen && invokeIn(idle, host, "返回系统", widthPhrase) && waitFor([&] {
                return !idle.hasEditingDraft() && idle.authoringOutcomeHandled && !idle.workspacePending
                    && idle.workspace == SystemControlView::Workspace::system;
            }, 12000) && idle.authored.routeStatus["reason"].toString() == "session-unchanged"
            && noStream() && idle.session == voicedFile && !voicedBytes.isEmpty() && voicedBytes == voicedFile.loadFileAsString()
            && unused.getSize() == 0 && idle.savedProgramme.savedVoicing());
        // Two real saved processors, deliberately stored in the opposite order to the cables.
        const auto pairFile = evidence.getChildFile("saved-pair.aura");
        ProcessGraph pair;
        juce::String voiceId, warmthId;
        const bool paired = [&] {
            if (!savedVoice || !loadedSaved || loaded.lanes[0]->slots.size() != 1
                || pair.loadSession(juce::JSON::parse(voicedFile), library).isNotEmpty()
                || pair.lanes.empty() || pair.lanes[0]->slots.size() != 1) return false;
            auto& row = pair.lanes[0]->slots;
            voiceId = row.front()->instanceId;
            warmthId = loaded.lanes[0]->slots.front()->instanceId;
            row.push_back(std::move(loaded.lanes[0]->slots.front()));
            loaded.lanes[0]->slots.clear();
            if (pair.setRoutingConnections({{"INPUT",0,warmthId,0,0},{"INPUT",1,warmthId,1,0},
                {warmthId,0,voiceId,0,0},{warmthId,1,voiceId,1,0},{voiceId,0,"OUTPUT",0,0},{voiceId,1,"OUTPUT",1,0}}).isNotEmpty()
                || !pairFile.replaceWithText(juce::JSON::toString(pair.session()))) return false;
            idle.selectSession(pairFile);
            return waitFor([&] { return idle.session == pairFile && idle.canSearchStoppedRack(); }, 5000);
        }();
        const auto pairBytes = pairFile.loadFileAsString();
        const auto clicked = [&](int i, const juce::String& id) -> juce::Button* {
            auto* contact = findButton(idle.programmeReadout, "programme-saved-" + juce::String(i));
            const auto& data = idle.programmeReadout.data();
            return data.savedChain() && data.rows[0].machines[size_t(i)].savedInstance == id
                && contact && contact->isShowing() && contact->isEnabled()
                && idle.getComponentAt(idle.getLocalPoint(contact, contact->getLocalBounds().getCentre())) == contact ? contact : nullptr;
        };
        auto* warmthKey = paired ? clicked(0, warmthId) : nullptr;
        const bool inOrder = warmthKey && clicked(1, voiceId) && noStream()
            && idle.screenshot(evidence.getChildFile("native-saved-pair.png")).isEmpty();
        check("saved insert keys follow the two real cables, not storage order", inOrder);
        const auto readyForEditor = [&](const juce::String& id) {
            if (!waitFor([&] { return idle.surfaceAccepted && !idle.workspacePending && reportedView(nativeSlot(host)) == 2; }, 18000)) return false;
            const auto settings = juce::JSON::parse(idle.authoringDirectory.getChildFile("authoring.json"));
            return settings["initialSavedInstance"].toString() == id && !settings.hasProperty("liveDraft") && noStream();
        };
        const auto backFromPair = [&](const juce::String& text) {
            return invokeIn(idle, host, "返回系统", text) && waitFor([&] {
                return !idle.hasEditingDraft() && !idle.workspacePending && idle.canSearchStoppedRack();
            }, 12000) && idle.authored.routeStatus["reason"].toString() == "session-unchanged" && noStream()
                && idle.session == pairFile && pairFile.loadFileAsString() == pairBytes;
        };
        if (inOrder) warmthKey->triggerClick();
        const bool visited = inOrder && readyForEditor(warmthId) && backFromPair({});
        check("clicking saved insert 01 opens it and returns without writing or starting audio", visited);
        const bool searched = visited && idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0}) && waitFor([&] {
            auto* box = juce::Component::getCurrentlyModalComponent();
            return box && box->findChildWithID("cabinet-machine-search");
        });
        auto* finder = searched ? juce::Component::getCurrentlyModalComponent()->findChildWithID("cabinet-machine-search") : nullptr;
        auto* field = finder ? dynamic_cast<juce::TextEditor*>(finder->findChildWithID("cabinet-machine-query")) : nullptr;
        auto* results = finder ? dynamic_cast<juce::ListBox*>(finder->findChildWithID("cabinet-machine-results")) : nullptr;
        if (field) field->setText(widthPhrase, false);
        if (field && field->onTextChange) field->onTextChange();
        const bool found = field && results && results->getListBoxModel() && results->getListBoxModel()->getNumRows() == 1 && results->getSelectedRow() == 0 && field->onReturnKey
            && idle.screenshot(evidence.getChildFile("native-saved-pair-find.png")).isEmpty();
        if (found) field->onReturnKey();
        else if (field && field->onEscapeKey) field->onEscapeKey();
        check("hearing search reaches insert 02 at its saved +26% and leaves both machines intact",
            found && readyForEditor(voiceId) && widthValue(true, "pair-width-read.json") && backFromPair(widthPhrase));
        auto ambiguous = juce::JSON::parse(pairFile);
        auto* wires = ambiguous["routing"]["connections"].getArray();
        if (wires && !wires->isEmpty())
        {
            const auto duplicate = wires->getFirst().clone();
            wires->add(duplicate);
            idle.updateSessionTitle(ambiguous, false);
            idle.updateControls();
        }
        check("ambiguous routing withdraws the saved stereo shortcuts without changing the source", paired
            && wires && wires->size() == 7 && !idle.programmeReadout.data().savedChain()
            && !findButton(idle.programmeReadout, "programme-saved-0") && pairFile.loadFileAsString() == pairBytes);
        const auto staleFile = evidence.getChildFile("replaced-pair.aura");
        const bool staged = paired && !staleFile.exists() && staleFile.replaceWithText(pairBytes);
        if (staged) idle.selectSession(staleFile);
        auto* staleKey = staged ? clicked(1, voiceId) : nullptr;
        const bool replaced = staleKey && staleKey->onClick && staleFile.replaceWithText(voicedBytes);
        if (replaced) staleKey->onClick();
        check("a replaced source cannot open the old second insert or silently edit the first", replaced
            && noStream() && !idle.hasEditingDraft() && !idle.workspacePending && !idle.ownsAuthoring()
            && staleFile.loadFileAsString() == voicedBytes && pairFile.loadFileAsString() == pairBytes);
        // Both inserts live in storage lane 1. The cable projection puts
        // Voicing in the second parallel strip instead.
        const auto parallelFile = evidence.getChildFile("saved-branches.aura");
        const bool branched = [&] {
            if (!paired || pair.lanes.size() != 1) return false;
            pair.addLane();
            if (pair.lanes.size() != 2) return false;
            pair.lanes[0]->name = "Amber";
            pair.lanes[1]->name = "Glass";
            std::vector<ProcessGraph::RouteConnection> edges;
            for (int branch = 0; branch < 2; ++branch)
            {
                const auto lane = pair.lanes[size_t(branch)]->instanceId;
                const auto effect = branch ? voiceId : warmthId;
                for (int c = 0; c < 2; ++c)
                {
                    edges.push_back({"INPUT", c, effect, c, 0});
                    edges.push_back({effect, c, lane, c, 0});
                    edges.push_back({lane, c, "MIX", c, branch});
                }
            }
            for (int c = 0; c < 2; ++c) edges.push_back({"MIX", c, "OUTPUT", c, 0});
            if (pair.setRoutingConnections(edges).isNotEmpty()
                || !parallelFile.replaceWithText(juce::JSON::toString(pair.session()))) return false;
            idle.selectSession(parallelFile);
            return idle.canSearchStoppedRack() && idle.programmeReadout.data().savedGroups;
        }();
        const auto branchBytes = parallelFile.loadFileAsString();
        const auto& banks = idle.programmeReadout.data().rows;
        const bool correctBank = branched && banks.size() == 2 && banks[0].savedChannel == 1 && banks[1].savedChannel == 2
            && banks[1].name == "Glass" && banks[1].machines.size() == 1 && banks[1].machines[0].savedInstance == voiceId
            && !findButton(idle.programmeReadout, "programme-saved-0") && findButton(idle.programmeReadout, "programme-find")
            && noStream() && idle.screenshot(evidence.getChildFile("native-branches.png")).isEmpty();
        check("parallel racks keep their actual strip addresses without a false serial order", correctBank);
        auto* amberKey = findButton(idle.programmeReadout, "programme-strip-0");
        auto* glassKey = findButton(idle.programmeReadout, "programme-strip-1");
        const bool direct = correctBank && amberKey && glassKey && amberKey->getTitle().contains("Amber")
            && glassKey->getTitle().contains("Glass") && glassKey->isShowing() && glassKey->isEnabled()
            && idle.getComponentAt(idle.getLocalPoint(glassKey, glassKey->getLocalBounds().getCentre())) == glassKey;
        if (direct) glassKey->triggerClick();
        check("Glass reaches its only panel from home even though that plug-in is stored in Amber",
            direct && readyForEditor(voiceId) && invokeIn(idle, host, "返回系统", {})
                && waitFor([&] { return !idle.hasEditingDraft() && !idle.workspacePending && idle.canSearchStoppedRack(); }, 12000)
                && idle.session == parallelFile && parallelFile.loadFileAsString() == branchBytes && noStream());
        const bool lookup = correctBank && idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0}) && waitFor([&] {
            auto* box = juce::Component::getCurrentlyModalComponent();
            return box && box->findChildWithID("cabinet-machine-search");
        });
        auto* branchBox = lookup ? juce::Component::getCurrentlyModalComponent()->findChildWithID("cabinet-machine-search") : nullptr;
        auto* queryBox = branchBox ? dynamic_cast<juce::TextEditor*>(branchBox->findChildWithID("cabinet-machine-query")) : nullptr;
        auto* rows = branchBox ? dynamic_cast<juce::ListBox*>(branchBox->findChildWithID("cabinet-machine-results")) : nullptr;
        const auto matches = [&](const juce::String& query) {
            if (!queryBox || !queryBox->onTextChange || !rows || !rows->getListBoxModel()) return -1;
            queryBox->setText(query, false);
            queryBox->onTextChange();
            return rows->getListBoxModel()->getNumRows();
        };
        check("the strip qualifier is exact, preserves negation and agrees with its actual channel number",
            matches("Amber " + widthPhrase) == 0 && matches("Gla " + widthPhrase) == 0
            && matches("Glass not too bright") == 0 && matches("channel 1 " + widthPhrase) == 0
            && matches("channel 2 " + widthPhrase) == 1);
        matches("Glass " + widthPhrase);
        const bool one = queryBox && rows && rows->getListBoxModel() && rows->getListBoxModel()->getNumRows() == 1
            && rows->getSelectedRow() == 0 && queryBox->onReturnKey
            && idle.screenshot(evidence.getChildFile("native-glass-width.png")).isEmpty();
        if (one) queryBox->onReturnKey();
        else if (queryBox && queryBox->onEscapeKey) queryBox->onEscapeKey();
        check("strip plus listening search edits the right saved fader and leaves the parallel route untouched",
            one && readyForEditor(voiceId) && widthValue(true, "branch-width-read.json")
            && invokeIn(idle, host, "返回系统", widthPhrase)
            && waitFor([&] { return !idle.hasEditingDraft() && !idle.workspacePending && idle.canSearchStoppedRack(); }, 12000)
            && idle.session == parallelFile && parallelFile.loadFileAsString() == branchBytes && noStream());
        const auto stackedFile = evidence.getChildFile("saved-parallel-stack.aura");
        const bool stacked = [&] {
            juce::String copy;
            if (!branched || !idle.canSearchStoppedRack() || pair.duplicateSlot(0, 1, 1, library, &copy).isNotEmpty()) return false;
            const auto amber = pair.lanes[0]->instanceId, glass = pair.lanes[1]->instanceId;
            std::vector<ProcessGraph::RouteConnection> edges;
            for (int c = 0; c < 2; ++c)
            {
                edges.push_back({"INPUT", c, warmthId, c, 0}); edges.push_back({warmthId, c, amber, c, 0});
                edges.push_back({"INPUT", c, copy, c, 0}); edges.push_back({copy, c, voiceId, c, 0});
                edges.push_back({voiceId, c, glass, c, 0}); edges.push_back({amber, c, "MIX", c, 0});
                edges.push_back({glass, c, "MIX", c, 1}); edges.push_back({"MIX", c, "OUTPUT", c, 0});
            }
            if (pair.setRoutingConnections(edges).isNotEmpty()
                || !stackedFile.replaceWithText(juce::JSON::toString(pair.session()))) return false;
            idle.selectSession(stackedFile);
            auto* key = findButton(idle.programmeReadout, "programme-strip-1");
            if (!key || !key->isShowing() || !key->isEnabled() || !key->getTitle().contains("Glass")) return false;
            key->triggerClick();
            return waitFor([&] {
                auto* box = juce::Component::getCurrentlyModalComponent();
                return box && box->findChildWithID("cabinet-machine-search");
            });
        }();
        const auto stackedBytes = stackedFile.loadFileAsString();
        auto* scope = stacked ? juce::Component::getCurrentlyModalComponent()->findChildWithID("cabinet-machine-search") : nullptr;
        auto* strip = scope ? findButton(*scope, "cabinet-scope-strip") : nullptr;
        auto* all = scope ? findButton(*scope, "cabinet-scope-all") : nullptr;
        auto* foundRows = scope ? dynamic_cast<juce::ListBox*>(scope->findChildWithID("cabinet-machine-results")) : nullptr;
        auto* searchField = scope ? dynamic_cast<juce::TextEditor*>(scope->findChildWithID("cabinet-machine-query")) : nullptr;
        const auto countRows = [&] { return foundRows && foundRows->getListBoxModel() ? foundRows->getListBoxModel()->getNumRows() : -1; };
        const bool scoped = strip && all && strip->getToggleState() && strip->getTitle().contains("Glass")
            && countRows() == 2 && idle.screenshot(evidence.getChildFile("native-branch-stack.png")).isEmpty();
        if (scoped && all->onClick) all->onClick();
        const bool expandedScope = scoped && countRows() == 3 && all->getToggleState();
        if (expandedScope && strip->onClick) strip->onClick();
        check("a multi-insert strip opens only its effects, swaps to the whole rack and back",
            expandedScope && countRows() == 2 && strip->getToggleState() && noStream());
        if (searchField && searchField->onEscapeKey) searchField->onEscapeKey();
        check("dismissing a strip list leaves both rack files and audio alone", stacked
            && waitFor([&] { return idle.canSearchStoppedRack(); }) && !idle.ownsAuthoring()
            && !stackedBytes.isEmpty() && stackedFile.loadFileAsString() == stackedBytes
            && parallelFile.loadFileAsString() == branchBytes && noStream());
        idle.selectSession(voicedFile);
        // Switch away before the worker can even show an exit prompt.
        idle.workspaceNodes.onClick();
        const auto openingPid = idle.authored.processId;
        const bool canPark = openingPid && idle.showingCabinetStartup() && idle.workspaceNodes.getToggleState()
            && idle.editButton.isEnabled() && idle.editButton.isShowing()
            && idle.editButton.getButtonText() == juce::String::fromUTF8("返回系统输出")
            && idle.getComponentAt(idle.editButton.getBounds().getCentre()) == &idle.editButton;
        if (canPark) idle.editButton.onClick();
        const bool parkedEarly = canPark && !idle.authoringVisible && !idle.workspacePending
            && idle.workspaceSystem.getToggleState() && waitFor([&] {
                return idle.surfaceAccepted && !idle.authoringVisible && !IsWindowVisible(nativeSlot(host));
            }, 18000);
        check("return during startup keeps a hidden draft and the saved sound intact",
            parkedEarly && idle.hasEditingDraft() && idle.authored.processId == openingPid
            && idle.session == voicedFile && voicedFile.loadFileAsString() == voicedBytes && noStream());
        if (parkedEarly) idle.workspaceNodes.onClick();
        check("the original child is ready on the requested page after a cold return",
            parkedEarly && waitFor([&] {
                return idle.authoringVisible && !idle.workspacePending && IsWindowVisible(nativeSlot(host))
                    && reportedView(nativeSlot(host)) == 1;
            }) && idle.authored.processId == openingPid && idle.workspaceNodes.getToggleState() && noStream());
        idle.requestClose();
        check("draft listening test releases its own isolated editor", waitFor([&] { return idle.canClose(); }, 12000));
    }
    NavigationWindow window; auto& view = window.view();
    if (profile) window.centreWithSize(1280, 840);
    view.preferencesFile = evidence.getChildFile("control-settings.json");
    view.stateRoot = evidence.getChildFile("state").getChildFile("routes");
    view.stateRoot.createDirectory(); view.session = {}; view.recentSessions.clear();
    if (profile) {
        view.selectSession(profileSession);
        check("profile selects the verified copy through the normal session setter", view.session == profileSession);
    }

    const auto click = [&](const char* id) { if (auto* button = findButton(view, id)) { button->triggerClick(); return true; } return false; };
    const auto root = static_cast<HWND>(window.getPeer()->getNativeHandle());
    check(profile ? "Nodes opens the selected profile session" : "Nodes directly creates an editable empty cabinet",
        (!profile || view.session == profileSession) && click("workspace-nodes")
        && waitFor([&] { return view.hasEditingDraft() && reportedView(nativeSlot(root)) == 1
            && (!profile || (view.surfaceAccepted && !view.workspacePending)); }, 18000));
    const auto slot = nativeSlot(root); const auto child = slot ? GetWindow(slot, GW_CHILD) : nullptr;
    DWORD pid = 0; if (child) GetWindowThreadProcessId(child, &pid);
    const auto process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid) : nullptr;
    const auto created = process ? nativeProcessCreation(process) : 0;
    check("cabinet is an actual separate live child", slot && child && process && pid != GetCurrentProcessId()
        && GetParent(child) == slot && created != 0 && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
    bool mixerVisiblePixels = false, nodesVisiblePixels = false;
    if (profile) {
        const auto slotProperty = "AuraCabinetHost-" + view.authoringHost.description()["nonce"].toString();
        const auto sameScene = [&] {
            DWORD childOwner = 0, slotOwner = 0;
            return process && created && pid != GetCurrentProcessId() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT
                && nativeProcessCreation(process) == created && IsWindow(child) && GetWindowThreadProcessId(child, &childOwner) && childOwner == pid
                && IsWindow(slot) && GetWindowThreadProcessId(slot, &slotOwner) && slotOwner == GetCurrentProcessId()
                && GetParent(slot) == root && GetParent(child) == slot && IsWindowVisible(child)
                && GetPropW(slot, slotProperty.toWideCharPointer()) == reinterpret_cast<HANDLE>(uintptr_t(1))
                && view.authored.processId == pid && view.authored.ownerCreated == created && view.surfaceAccepted
                && view.authored.routeStatus["surface"]["hwnd"].toString() == juce::String(uint64_t(reinterpret_cast<uintptr_t>(child)))
                && view.authoringHost.accepts(view.authored.routeStatus["surface"], pid)
                && view.session == profileSession && view.hasEditingDraft() && !view.workspacePending && reportedView(slot) == 1
                && !view.ownsRoute() && !view.audioRunning();
        };
        const bool identity = sameScene();
        check("profile admits exact child creation, HWND, nonce and selected Nodes session", identity);
        const bool armed = identity && view.beginUiResponsivenessProfile(parentProfile, 20000, 30000).wasOk();
        check("full parent observer starts after strict child admission", armed);
        if (armed) {
            // Child arming precedes this identity poll. Actual report QPC windows define overlap, not the nominal delays.
            // Pump the existing initialise-time message loop; no screenshots, tab switches or route admission during sampling.
            bool stable = true, ready = false; juce::var parentReport, childReport; uint64_t nextPoll = 0;
            const bool reports = waitFor([&] {
                if (ready) return true; // waitFor calls its predicate once more after leaving the pump.
                const auto now = GetTickCount64(); if (now < nextPoll) return false; nextPoll = now + 100;
                stable = stable && sameScene(); if (!stable) return ready = true;
                if (!parentProfile.existsAsFile() || !childProfile.existsAsFile()) return false;
                parentReport = juce::JSON::parse(parentProfile); childReport = juce::JSON::parse(childProfile);
                return ready = parentReport.isObject() && childReport.isObject();
            }, 55000);
            check("profile keeps the same live Nodes scene without an audio route", stable && sameScene());
            check("both existing observers naturally complete within the bounded wait", reports && stable
                && parentReport["reason"].toString() == "completed" && childReport["reason"].toString() == "completed"
                && parentReport["captured"] == juce::var(true) && childReport["captured"] == juce::var(true)
                && static_cast<juce::int64>(parentReport["pid"]) == GetCurrentProcessId()
                && static_cast<juce::int64>(childReport["pid"]) == pid
                && double(parentReport["captureWallMs"]) >= 20000 && double(childReport["captureWallMs"]) >= 20000
                && childReport["apiWheelRequested"] == juce::var(true) && childReport["apiWheelCalls"].size() > 0);
        }
    }
    if (!profile && slot && child && process) {
        const auto switchStarted = juce::Time::getMillisecondCounterHiRes();
        check("Mixer tab switches the same child in one click", click("workspace-mixer") && waitFor([&] { return reportedView(slot) == 2; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
        checks.getReference(checks.size() - 1).getDynamicObject()->setProperty("triggerToReportedMixerMs",
            juce::Time::getMillisecondCounterHiRes() - switchStarted);
        check("native mixer PrintWindow output retained (compositor pixels not assumed)", captureChild(child, evidence.getChildFile("native-draft-mixer.png"), mixerVisiblePixels));
        check("System tab parks rather than cancels draft", click("workspace-system") && waitFor([&] { return !IsWindowVisible(slot); })
            && view.hasEditingDraft() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
        check("Nodes tab resumes exact parked child", click("workspace-nodes") && waitFor([&] { return IsWindowVisible(slot) && reportedView(slot) == 1; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
        check("native node PrintWindow output retained (compositor pixels not assumed)", captureChild(child, evidence.getChildFile("native-draft-nodes.png"), nodesVisiblePixels));
        check("parent persistent navigation captured", view.screenshot(evidence.getChildFile("native-parent-navigation.png")).isEmpty());
        const bool parkedNodes = click("workspace-system") && waitFor([&] { return !IsWindowVisible(slot); });
        if (parkedNodes && view.programmeReadout.isShowing()) view.programmeReadout.triggerClick();
        check("programme resumes the same parked draft in its last acknowledged Nodes view",
            parkedNodes && waitFor([&] { return IsWindowVisible(slot) && reportedView(slot) == 1; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot && !view.ownsRoute());
        check("Effect Rack switches the resumed draft without replacing the child",
            click("workspace-mixer") && waitFor([&] { return reportedView(slot) == 2; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
        check("Advanced Wiring still returns to the same draft without replacing the child",
            click("workspace-nodes") && waitFor([&] { return reportedView(slot) == 1; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
    }
    // Actual child continuity; only route admission below is emulated. No
    // audio stream/default change or physical-stop claim follows from this.
    const auto admitRoute = [&] {
        view.observed.phase = RouteProcess::Phase::active; view.observed.cleanupComplete = false;
        view.observed.processId = GetCurrentProcessId(); view.observed.ownerCreated = nativeProcessCreation(GetCurrentProcess());
        view.routeDirectory = view.stateRoot.getChildFile("emulated-active-route");
    };
    if (!profile && process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        admitRoute(); view.authoringForRunning = true; view.graphFlow = SystemControlView::GraphFlow::editing;
        view.startStop();
        check("manual audio Stop preserves the exact live cabinet as an offline draft", view.hasEditingDraft()
            && !view.authoringForRunning && view.graphFlow == SystemControlView::GraphFlow::idle
            && view.retainedStoppedDraftCurrent() && GetParent(child) == slot
            && nativeProcessCreation(process) == created && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
        admitRoute(); view.startStop(); view.pollGraphEditing();
        check("repeated Stop and graph polling preserve that same child", view.hasEditingDraft()
            && view.retainedStoppedDraftCurrent() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT && GetParent(child) == slot);
        view.startStop();
        check("audio cannot restart before retained cabinet is saved or discarded", !view.route.snapshot().processId
            && view.hasEditingDraft() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
        check("stopped cabinet still switches to mixer without replacing child", click("workspace-mixer")
            && waitFor([&] { return reportedView(slot) == 2; }) && GetParent(child) == slot && nativeProcessCreation(process) == created);
    }
    // Explicit test-owner cleanup remains noninteractive and bounded; no user
    // discard action or new audio route is inferred from a view switch.
    profileInput.close();
    view.requestClose();
    check("owned draft naturally closes after explicit owner shutdown", waitFor([&] { return view.canClose(); }, 12000)
        && (!process || WaitForSingleObject(process, 0) == WAIT_OBJECT_0));
    if (process) CloseHandle(process);
    // Save/checkpoint precedence is tested separately with admitted terminal
    // records and real isolated files, not claimed as a native child Save action.
    {
        auto saved = std::make_unique<SystemControlView>(false); saved->stopTimer();
        saved->preferencesFile = evidence.getChildFile("precedence-settings.json");
        saved->stateRoot = evidence.getChildFile("precedence"); saved->stateRoot.createDirectory();
        const auto rootDirectory = saved->stateRoot;
        const auto scene = "{\"schema\":1,\"protection\":false,\"lanes\":[{}],\"master\":{},\"audio\":{}}";
        const auto arm = [&] {
            saved->closing = saved->stopAfterControls = saved->snapshotAccepted = false;
            saved->supersededStoppedRoute = {}; saved->routeDirectory = rootDirectory.getChildFile("old-route");
            saved->authoringDirectory = rootDirectory.getChildFile("retained-draft");
            saved->routeDirectory.createDirectory(); saved->authoringDirectory.createDirectory();
            saved->session = rootDirectory.getChildFile("original.aura"); saved->session.replaceWithText(scene);
            saved->routeDirectory.getChildFile("worker-session.aura").replaceWithText(scene);
            saved->authoringDirectory.getChildFile("authored-session.aura").replaceWithText(scene);
            saved->observed = {}; saved->observed.phase = RouteProcess::Phase::stopped;
            saved->observed.cleanupComplete = saved->observed.exitCodeValid = true;
            auto* stopped = new juce::DynamicObject(); stopped->setProperty("sessionSnapshotSaved", true);
            saved->observed.routeStatus = juce::var(stopped);
            saved->authored = {}; saved->authored.phase = RouteProcess::Phase::stopped;
            saved->authored.cleanupComplete = saved->authored.exitCodeValid = true;
            saved->authored.processId = 17; saved->authored.ownerCreated = 23;
            auto* authored = new juce::DynamicObject(); authored->setProperty("sessionSnapshotSaved", true);
            saved->authored.routeStatus = juce::var(authored); saved->authoringForRunning = false;
            saved->retainedStoppedDraft = SystemControlView::RetainedStoppedDraft{
                saved->routeDirectory, saved->authoringDirectory, saved->authored.processId, saved->authored.ownerCreated};
        };
        arm(); const auto original = saved->session;
        saved->authoringDirectory.getChildFile("authored-session.aura").replaceWithText("{}");
        check("invalid draft cannot acquire priority over old checkpoint", !saved->acceptAuthoredSession()
            && saved->session == original && saved->supersededStoppedRoute == juce::File() && !saved->snapshotAccepted);
        saved->authoringDirectory.getChildFile("authored-session.aura").replaceWithText(scene);
        check("valid saved retained draft becomes next session without claiming worker checkpoint", saved->acceptAuthoredSession()
            && saved->session == saved->authoringDirectory.getChildFile("authored-session.aura")
            && saved->supersededStoppedRoute == saved->routeDirectory && !saved->snapshotAccepted);
        const auto chosen = saved->session;
        check("late old worker checkpoint cannot overwrite the saved retained draft", !saved->acceptStoppedSession() && saved->session == chosen);
        arm();
        saved->authoringForRunning = true;
        saved->graphFlow = SystemControlView::GraphFlow::editing;
        saved->authored.routeStatus.getDynamicObject()->setProperty("reason", "preset-saved");
        const auto previousSequence = saved->pendingGraphSequence;
        check("saving a preset during live editing leaves the route graph and selected sound alone", saved->acceptAuthoredSession()
            && saved->session == original && saved->graphFlow == SystemControlView::GraphFlow::idle
            && saved->pendingGraphSequence == previousSequence && !saved->pendingGraphSession.exists());
        arm();
        saved->authored.routeStatus.getDynamicObject()->setProperty("reason", "preset-saved");
        const auto preset = saved->authoringDirectory.getChildFile("authored-session.aura");
        const bool savedForLater = saved->acceptAuthoredSession();
        const auto preferences = juce::JSON::parse(saved->preferencesFile);
        check("saving a preset through a Stop race keeps current and restart input separate from the copy", savedForLater
            && saved->session == original && saved->supersededStoppedRoute == juce::File()
            && preferences["session"].toString() == original.getFullPathName()
            && preferences["recentSessions"][0].toString() == preset.getFullPathName()
            && saved->acceptStoppedSession() && saved->session == saved->routeDirectory.getChildFile("worker-session.aura"));
        arm(); saved->authored.cleanupComplete = false; saved->authored.phase = RouteProcess::Phase::active;
        check("already finished old worker waits while retained child still edits", !saved->acceptStoppedSession());
        saved->authored.cleanupComplete = true; saved->authored.phase = RouteProcess::Phase::stopped;
        check("draft still wins when old worker completed first", saved->acceptAuthoredSession() && !saved->acceptStoppedSession()
            && saved->session == saved->authoringDirectory.getChildFile("authored-session.aura"));
        arm(); saved->authored.routeStatus.getDynamicObject()->setProperty("sessionSnapshotSaved", false);
        check("discarded draft allows the verified old checkpoint", !saved->acceptAuthoredSession() && saved->acceptStoppedSession()
            && saved->session == saved->routeDirectory.getChildFile("worker-session.aura") && saved->snapshotAccepted);
        arm(); saved->authored.forced = true;
        check("forced editor exit cannot manufacture a saved retained draft", !saved->acceptAuthoredSession()
            && saved->supersededStoppedRoute == juce::File() && saved->acceptStoppedSession());
        arm(); const auto binding = *saved->retainedStoppedDraft;
        saved->authored.ownerCreated++;
        check("retained draft binding rejects a changed editor creation", !saved->retainedStoppedDraftCurrent());
        saved->authored.ownerCreated = binding.created; saved->authoringDirectory = rootDirectory.getChildFile("another-editor");
        check("retained draft binding rejects another editor directory", !saved->retainedStoppedDraftCurrent());
        arm(); saved->acceptAuthoredSession(); saved->snapshotAccepted = false;
        saved->routeDirectory = rootDirectory.getChildFile("new-route"); saved->routeDirectory.createDirectory();
        saved->routeDirectory.getChildFile("worker-session.aura").replaceWithText(scene);
        check("saved draft priority cannot suppress another route epoch", saved->acceptStoppedSession()
            && saved->session == saved->routeDirectory.getChildFile("worker-session.aura"));
        saved->observed = {}; saved->authored = {};
    }
    auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("failed", failed);
    result->setProperty("childPid", juce::int64(pid)); result->setProperty("childCreated", juce::String(created));
    result->setProperty("mixerPrintWindowContainsPixels", mixerVisiblePixels);
    result->setProperty("nodesPrintWindowContainsPixels", nodesVisiblePixels);
    result->setProperty("scope", profile
        ? "Full SystemControl parent and identity-bound authoring child, fixed Nodes session; existing observers only. Synthetic JUCE wheel calls and an initialise-time nested message pump are not physical input, ordinary event-loop qualification, DWM FPS or GPU completion. No active audio route is admitted. Save/checkpoint precedence checks occur after owner cleanup."
        : "Actual native parent and separate authoring child; manual-stop route admission emulated. Save/checkpoint precedence uses isolated admitted terminal fixtures. No physical audio-stop, child Save, device playback or third-party editor qualification.");
    return juce::var(result);
}
}
