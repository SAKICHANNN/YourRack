#include "ui/SystemControlView.h"
#include "audio/ProcessGraph.h"
#include <windows.h>

namespace aura {
juce::var SystemControlView::inputCaptionStabilityChecks(const juce::File& evidence)
{
    juce::Array<juce::var> checks, observations; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    const auto drain = []
    {
        auto done = std::make_shared<bool>(false); juce::MessageManager::callAsync([done] { *done = true; });
        const auto until = GetTickCount64() + 1500;
        while (!*done && GetTickCount64() < until)
        {
            MSG message{}; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
            Sleep(1);
        }
        return *done;
    };
    struct TextProbe final : juce::Value::Listener
    { int changes = 0; void valueChanged(juce::Value&) override { ++changes; } } textProbe;
    struct CacheProbe final : juce::CachedComponentImage
    {
        int invalidations = 0;
        void paint(juce::Graphics&) override {}
        bool invalidateAll() override { ++invalidations; return false; }
        bool invalidate(const juce::Rectangle<int>&) override { ++invalidations; return false; }
        void releaseResources() override {}
    };
    SystemControlView view(false, false, false); view.stopTimer(); view.preferencesFile = {};
    view.stateRoot = evidence.getChildFile("caption-isolated-routes"); view.setSize(1040, 720);
    view.mode.setSelectedId(4, juce::dontSendNotification); view.asioInputMode = true; view.asioSystemMode = false;
    view.advancedSettingsOpen = true; view.updateControls(); view.resized(); drain();
    auto* cache = new CacheProbe; view.inputReceptionControl.setCachedComponentImage(cache);
    // A visible isolated control records invalidation requests without a peer
    // or audio device. These counts are not presented frames or OS input.
    view.inputReceptionControl.setVisible(true);
    view.defaultIngress.getTextValue().addListener(&textProbe);
    cache->invalidations = 0; textProbe.changes = 0;
    view.inputReceptionControl.setButtonText("probe"); view.defaultIngress.setText("probe", juce::dontSendNotification);
    const bool drained = drain();
    check("caption observers detect a real text change and a visible control invalidation", drained
        && cache->invalidations > 0 && textProbe.changes > 0);
    for (int scenario = 0; scenario < 4; ++scenario)
    {
        view.mode.setSelectedId(scenario == 3 ? 1 : 4, juce::dontSendNotification);
        view.asioInputMode = scenario < 2; view.asioSystemMode = scenario == 1;
        view.updateControls(); view.resized(); drain();
        view.inputReceptionControl.setVisible(true); cache->invalidations = 0; textProbe.changes = 0;
        const auto preferences = juce::JSON::toString(view.preferences());
        const auto caption = view.defaultIngress.getText(), tooltip = view.defaultIngress.getTooltip();
        const auto button = view.inputReceptionControl.getButtonText();
        for (int i = 0; i < 100; ++i) view.updateControls(true);
        const bool settled = drain();
        auto* row = new juce::DynamicObject; row->setProperty("scenario", scenario); row->setProperty("caption", caption);
        row->setProperty("button", button); row->setProperty("valueCallbacks", textProbe.changes);
        row->setProperty("buttonInvalidations", cache->invalidations); observations.add(juce::var(row));
        check(scenario == 0 ? "manual ASIO input refresh publishes no transient captions"
            : scenario == 1 ? "system ASIO input refresh publishes no transient captions"
            : scenario == 2 ? "ordinary ASIO output refresh retains its final caption"
            : "Windows shared input refresh retains its final caption", settled && textProbe.changes == 0
            && cache->invalidations == 0 && caption == view.defaultIngress.getText() && tooltip == view.defaultIngress.getTooltip()
            && button == view.inputReceptionControl.getButtonText() && preferences == juce::JSON::toString(view.preferences()));
        check(scenario == 0 ? "manual ASIO input keeps its existing same-driver meaning"
            : scenario == 1 ? "system ASIO input keeps its existing system-wiring meaning"
            : scenario == 2 ? "ordinary ASIO output keeps its existing manual-wiring meaning"
            : "Windows input keeps its non-ASIO meaning", scenario < 2
                ? button == juce::String::fromUTF8("ASIO 输入 · 同一驱动") && tooltip == view.srcPlan().detail
                    && caption == juce::String::fromUTF8(scenario == 0 ? "ASIO · 同驱动输入" : "ASIO · 系统接线")
                : !button.contains("ASIO") && (scenario == 2 ? caption == juce::String::fromUTF8("ASIO · 手动接线") : !caption.contains("ASIO")));
    }
    view.defaultIngress.getTextValue().removeListener(&textProbe); view.inputReceptionControl.setCachedComponentImage(nullptr);
    check("caption refresh neither discovers a driver nor owns an audio route", !view.ownsRoute() && !view.ownsAuthoring()
        && !view.route.snapshot().processId && !view.authoring.snapshot().processId && view.selectedAsioDriver.empty());
    auto* result = new juce::DynamicObject; result->setProperty("checks", checks); result->setProperty("observations", observations);
    result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("scope", "Device-free component refresh and positive-controlled Value/cache-invalidation observers only. No peer frames, native FPS, OS input, driver discovery or audio qualification.");
    return juce::var(result);
}
juce::var SystemControlView::inputUsabilityChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const char* name, bool ok) {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", ok);
        cases.add(juce::var(row)); failed += !ok;
    };
    const auto pump = [](const std::function<bool()>& done) {
        MSG message{}; const auto until = GetTickCount64() + 2500;
        while (!done() && GetTickCount64() < until)
            if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
            } else Sleep(1);
        return done();
    };
    {
        auto frontOwner = std::unique_ptr<SystemControlView>(new SystemControlView(false, false, false)); auto& front = *frontOwner;
        front.stopTimer(); front.setSize(1040, 720); front.preferencesFile = {};
        front.mode.setSelectedId(1, juce::dontSendNotification);
        front.source.clear(juce::dontSendNotification); front.output.clear(juce::dontSendNotification);
        front.updateControls(); front.resized();
        const auto setupKey = front.start.getBounds();
        const auto destination = front.defaultIngress.getBounds();
        check("empty INPUT puts its single setup action beside the current Windows destination",
            !front.inputActions.isVisible() && !front.inputPairPlayback.isVisible() && front.start.isVisible()
            && front.start.isEnabled() && front.start.getProperties()["auraButtonRole"].toString() == "wiring"
            && front.firstSetupOnInterface && front.defaultIngress.isVisible() && !front.sourceActivity.isVisible()
            && !front.outputActivity.isVisible() && !setupKey.isEmpty() && !destination.isEmpty()
            && front.getLocalBounds().contains(setupKey.getUnion(destination))
            && setupKey.getRight() < destination.getX() && setupKey.getCentreY() == destination.getCentreY()
            && setupKey.getBottom() < front.source.getY());
        check("empty first-use render writes", front.screenshot(evidence.getChildFile("input-empty-1040.png")).isEmpty());
        front.endpoints = {{L"empty-fixture", L"Fixture input", EndpointFlow::capture}};
        front.source.addItem("Fixture input", 1); front.source.setSelectedId(1, juce::dontSendNotification);
        front.updateControls(); front.resized();
        check("choosing INPUT restores its menu and wiring without covering the readout", front.inputActions.isVisible()
            && front.inputPairPlayback.isVisible() && front.inputPairPlayback.isEnabled()
            && !front.firstSetupOnInterface && front.sourceActivity.isVisible() && front.source.isVisible()
            && front.sourceActivity.getWidth() > 0 && front.sourceActivity.getWidth() < front.source.getWidth()
            && front.sourceActivity.getX() == front.source.getX() && front.inputActions.getRight() == front.source.getRight()
            && front.sourceActivity.getRight() < front.inputActions.getX());
        front.source.setSelectedId(0, juce::dontSendNotification); front.updateControls(); front.resized();
        check("clearing INPUT restores the exact setup row and no hidden input activity", !front.inputActions.isVisible()
            && !front.sourceActivity.isVisible() && front.firstSetupOnInterface
            && front.defaultIngress.isVisible() && front.defaultIngress.getBounds() == destination
            && front.start.isVisible() && front.start.getBounds() == setupKey);
        front.displayedHeldEndpoint = HeldEndpointChoice{"empty-fixture", "Retained input", "fixture", EndpointFlow::capture, true};
        front.layoutInputActions();
        check("retained INPUT remains reachable without a current selection", front.inputActions.isVisible()
            && front.inputPairPlayback.isVisible());
        front.displayedHeldEndpoint.reset();
        front.pendingDefaultRecovery.message = "Fixture recovery"; front.pendingDefaultRecovery.recoverable = false;
        front.updateControls(); front.resized();
        check("recovery without INPUT retains both direct actions and the auxiliary path", front.inputActions.isVisible()
            && front.systemConnect.isVisible() && front.soundRecovery.isVisible()
            && !front.systemConnect.getBounds().intersects(front.soundRecovery.getBounds()));
        front.pendingDefaultRecovery = {}; front.mode.setSelectedId(4, juce::dontSendNotification);
        front.updateControls(); front.resized();
        check("ASIO keeps its system-entry menu even before INPUT selection", front.inputActions.isVisible());
        front.showSoundSettings(true);
        check("ASIO entry remains visible in Settings", front.inputActions.isVisible()
            && front.getLocalBounds().contains(front.inputActions.getBounds()));
        const auto auxiliaryX = front.inputActions.getX();
        front.mode.setSelectedId(1, juce::dontSendNotification); front.updateControls(); front.resized();
        InputActionPresentation urgent; urgent.urgent = true; front.layoutInputActions(urgent);
        check("hidden auxiliary leaves no empty slot ahead of an urgent Settings action", !front.inputActions.isVisible()
            && front.systemConnect.isVisible() && front.systemConnect.getX() == auxiliaryX);
        urgent.steadyPlayback = true;
        front.layoutInputActions(urgent);
        check("advanced settings keep their original relay key", front.systemConnect.isVisible() && !front.stopPolicyReadout.isVisible());
        front.showSoundSettings(false);
        {
            const juce::ScopedValueSetter<bool> ordinary(front.holdDirectOutput, false);
            front.layoutInputActions(urgent);
            const auto slot = front.stopPolicyReadout.getBounds();
            check("stable front panel replaces the duplicate Stop action with the return destination",
                !front.systemConnect.isVisible() && front.stopPolicyReadout.isVisible() && !slot.isEmpty()
                && front.getLocalBounds().contains(slot) && !front.stopPolicyReadout.getWantsKeyboardFocus()
                && front.stopPolicyReadout.getText().contains(juce::String::fromUTF8("恢复原输出")));
            front.holdDirectOutput = true;
            front.layoutInputActions(urgent);
            check("held input warns about silence in the same space",
                front.stopPolicyReadout.getBounds() == slot && front.stopPolicyReadout.getText().contains(juce::String::fromUTF8("可能无声")));
            urgent.steadyPlayback = false;
            front.layoutInputActions(urgent);
            check("an urgent action restores its clickable surface in place",
                front.systemConnect.isVisible() && !front.stopPolicyReadout.isVisible() && front.systemConnect.getBounds() == slot);
        }
        InputActionPresentation testing; testing.testing = testing.auxiliary = true; front.layoutInputActions(testing);
        check("test presentation retains an independent Stop at the column end", front.inputActions.isVisible()
            && front.inputTestButton.isVisible() && front.inputTestButton.isEnabled()
            && front.source.isVisible() && front.sourceActivity.isVisible()
            && front.inputTestButton.getRight() == front.source.getRight()
            && !front.inputActions.getBounds().intersects(front.inputTestButton.getBounds())
            && !front.sourceActivity.getBounds().intersects(front.inputActions.getBounds()));
        front.updateControls(); front.resized();
        for (const bool exclusive : {false, true})
        {
            front.mode.setSelectedId(exclusive ? 2 : 1, juce::dontSendNotification);
            const auto menu = front.listeningSetupMenu();
            juce::Array<int> topActions;
            const auto expectedBufferIds = exclusive ? juce::Array<int>{6, 8, 11} : juce::Array<int>{6, 8};
            int groups = 0; bool bufferGroup = false, recoveryGroup = false;
            juce::PopupMenu::MenuItemIterator top(menu);
            while (top.next())
            {
                const auto& item = top.getItem();
                if (item.itemID > 0) topActions.add(item.itemID);
                if (!item.subMenu) continue;
                ++groups;
                juce::Array<int> ids; juce::PopupMenu::MenuItemIterator child(*item.subMenu);
                while (child.next()) if (child.getItem().itemID > 0) ids.add(child.getItem().itemID);
                if (item.text == juce::String::fromUTF8("更多缓冲方案")) bufferGroup = ids == expectedBufferIds;
                if (item.text == juce::String::fromUTF8("故障恢复")) recoveryGroup = ids == juce::Array<int>{5, 9, 10};
            }
            check(exclusive ? "exclusive listening menu keeps the unavailable compact profile in advanced buffers"
                            : "shared listening menu keeps advanced buffers and omits the exclusive compact profile",
                topActions == juce::Array<int>{3, 4, 1, 2, 7, 12} && groups == 4 && bufferGroup && recoveryGroup);
        }
        bool states = true;
        for (const bool asio : {false, true}) for (int flags = 0; flags < 8; ++flags)
        {
            front.mode.setSelectedId(asio ? 4 : 1, juce::dontSendNotification); front.asioSystemMode = true;
            front.automaticRecovery = (flags & 1) != 0; front.systemRecoveryEnabled = (flags & 2) != 0;
            front.holdDirectOutput = (flags & 4) != 0; const auto menu = front.listeningSetupMenu();
            bool parent = false; juce::PopupMenu::MenuItemIterator parents(menu);
            while (parents.next()) if (parents.getItem().text == juce::String::fromUTF8("故障恢复"))
                parent = parents.getItem().subMenu && parents.getItem().isTicked == (flags != 0);
            int found = 0; juce::PopupMenu::MenuItemIterator leaves(menu, true);
            while (leaves.next())
            {
                const auto& item = leaves.getItem();
                if (item.itemID == 5) { ++found; states &= item.isTicked == bool(flags & 1) && item.isEnabled == !asio; }
                if (item.itemID == 9) { ++found; states &= item.isTicked == bool(flags & 2) && item.isEnabled == (!asio && !(flags & 4)); }
                if (item.itemID == 10) { ++found; states &= item.isTicked == bool(flags & 4) && item.isEnabled; }
            }
            states &= parent && found == 3;
        }
        check("recovery grouping retains each policy state and exposes any enabled policy on its parent", states);
        front.automaticRecovery = front.systemRecoveryEnabled = front.holdDirectOutput = false;
        check("first-use and menu checks create no preferences route signal or default lease", !front.preferencesFile.existsAsFile()
            && !front.route.snapshot().processId && !front.authoring.snapshot().processId && !front.inputTest.active()
            && !front.defaultLease.active() && front.defaultLease.canClose());
    }
    auto storage = std::make_unique<SystemControlView>(false); auto& view = *storage;
    view.stopTimer(); view.setSize(1040, 720);
    view.preferencesFile = evidence.getChildFile("not-written-settings.json");
    view.stateRoot = evidence.getChildFile("not-started-routes");
    auto graph = std::make_unique<ProcessGraph>();
    view.session = evidence.getChildFile("stopped-fixture.aura");
    check("stopped fixture session saves without opening audio", view.session.replaceWithText(juce::JSON::toString(graph->session())));
    view.endpoints = {{L"ui-input", L"Fixture input"}, {L"ui-output", L"Fixture DAC"}, {L"ui-playback", L"Fixture playback"}};
    view.endpoints[0].flow = EndpointFlow::capture;
    view.source.clear(juce::dontSendNotification); view.source.addItem("Fixture input", 1); view.source.setSelectedId(1, juce::dontSendNotification);
    view.output.clear(juce::dontSendNotification); view.output.addItem("Fixture DAC", 2); view.output.setSelectedId(2, juce::dontSendNotification);
    view.updateControls(); view.resized();
    const auto before = juce::JSON::toString(view.preferences());
    check("ordinary input offers one wiring action and a discoverable auxiliary menu", view.inputPairPlayback.isVisible()
        && view.inputActions.isVisible() && !view.systemConnect.isVisible() && !view.inputTestButton.isVisible() && !view.soundRecovery.isVisible());
    check("input menu stays separate from the status readout", !view.inputActions.getBounds().intersects(view.sourceActivity.getBounds())
        && view.getLocalBounds().contains(view.inputActions.getBounds()));
    check("ordinary main render writes", view.screenshot(evidence.getChildFile("input-main-1040.png")).isEmpty());
    view.inputActions.triggerClick();
    const bool setupMenu = pump([] { auto* menu = juce::Component::getCurrentlyModalComponent(); return menu && menu->getName() == "menu"; });
    if (setupMenu) juce::Component::getCurrentlyModalComponent()->exitModalState(1);
    check("actual input menu directly opens the guarded system wiring panel", setupMenu && pump([&] { return view.inspection == Inspection::wiring; }));
    check("opening wiring changes no saved preferences and starts no route", before == juce::JSON::toString(view.preferences()) && !view.ownsRoute());
    view.hideInspection();
    view.inputActions.triggerClick();
    const bool auxiliary = pump([] { auto* menu = juce::Component::getCurrentlyModalComponent(); return menu && menu->getName() == "menu"; });
    juce::Component::SafePointer<juce::Component> oldMenu(juce::Component::getCurrentlyModalComponent());
    if (auxiliary) oldMenu->exitModalState(2);
    const bool pairing = auxiliary && pump([&] { auto* menu = juce::Component::getCurrentlyModalComponent(); return menu && menu->getName() == "menu" && (!oldMenu || menu != oldMenu.getComponent()); });
    check("manual pairing remains reachable as an explicit separate submenu", pairing);
    juce::PopupMenu::dismissAllActiveMenus();
    auto drained = std::make_shared<bool>(false); juce::MessageManager::callAsync([drained] { *drained = true; }); pump([&] { return *drained; });
    check("pairing menu cancellation retains the exact configuration", before == juce::JSON::toString(view.preferences()) && !view.manualInputPlayback);
    view.showSoundSettings(true);
    view.inputActions.triggerClick();
    const bool settingsMenu = pump([] { auto* menu = juce::Component::getCurrentlyModalComponent(); return menu && menu->getName() == "menu"; });
    oldMenu = juce::Component::getCurrentlyModalComponent();
    if (settingsMenu) oldMenu->exitModalState(2);
    const bool settingsPair = settingsMenu && pump([&] { auto* menu = juce::Component::getCurrentlyModalComponent(); return menu && menu->getName() == "menu" && (!oldMenu || menu != oldMenu.getComponent()); });
    check("first visit to Settings can open the actual manual pairing submenu", settingsPair && !view.sourceSetup);
    juce::PopupMenu::dismissAllActiveMenus();
    drained = std::make_shared<bool>(false); juce::MessageManager::callAsync([drained] { *drained = true; }); pump([&] { return *drained; });
    view.showSoundSettings(false);
    int windowsOpened = 0; view.openSoundSettingsAction = [&] { ++windowsOpened; return true; };
    auto stale = view.inputActionsSelection(); ++view.systemOutputBindingRevision; stale(4);
    check("expired input menu cannot act after a wiring revision", windowsOpened == 0
        && view.notice.contains(juce::String::fromUTF8("重新打开输入菜单")));
    view.pendingDefaultRecovery.message = juce::String::fromUTF8("Fixture recovery requires attention");
    view.pendingDefaultRecovery.journal = evidence.getChildFile("not-a-real-journal.json");
    view.pendingDefaultRecovery.recoverable = false;
    view.updateControls(); view.resized();
    check("failed automatic recovery exposes Windows settings directly", view.systemConnect.isVisible()
        && !view.systemConnect.isEnabled() && view.soundRecovery.isVisible() && view.soundRecovery.isEnabled()
        && !view.inputPairPlayback.isVisible());
    view.showSoundSettings(true);
    check("settings retain recovery and manual fallback controls", view.systemConnect.isVisible() && view.soundRecovery.isVisible()
        && !view.systemConnect.getBounds().intersects(view.soundRecovery.getBounds())
        && view.getLocalBounds().contains(view.soundRecovery.getBounds()));
    check("settings recovery render writes", view.screenshot(evidence.getChildFile("input-recovery-settings-1040.png")).isEmpty());
    view.inputActions.triggerClick();
    const bool windowsMenu = pump([] { auto* menu = juce::Component::getCurrentlyModalComponent(); return menu && menu->getName() == "menu"; });
    if (windowsMenu) juce::Component::getCurrentlyModalComponent()->exitModalState(4);
    check("actual Windows menu item reaches only the injected settings opener", windowsMenu && pump([&] { return windowsOpened == 1; }));
    // This is a presentation fixture, not a live test-signal process.
    auto active = view.inputActionPresentation(); active.testing = true;
    view.layoutInputActions(active);
    check("active-test presentation keeps a distinct enabled Stop in settings", view.inputTestButton.isVisible()
        && view.inputTestButton.isEnabled() && view.inputTestButton.getButtonText() == juce::String::fromUTF8("停止测试音")
        && !view.inputTestButton.getBounds().intersects(view.inputActions.getBounds())
        && !view.inputTestButton.getBounds().intersects(view.soundRecovery.getBounds()));
    check("settings active-test presentation renders", view.screenshot(evidence.getChildFile("input-test-stop-settings-1040.png")).isEmpty());
    view.inputTestButton.onClick();
    check("expired direct Stop cannot launch a new signal", !view.inputTest.active() && view.inputTest.poll().processId == 0);
    view.displayedHeldEndpoint = HeldEndpointChoice{"ui-input", "Fixture retained input", "fixture-binding", EndpointFlow::capture, true};
    active = view.inputActionPresentation(); active.testing = true; view.layoutInputActions(active);
    check("full settings recovery toolbar and Stop have separate hit targets",
        !view.inputTestButton.getBounds().intersects(view.inputPairPlayback.getBounds())
        && !view.inputTestButton.getBounds().intersects(view.systemConnect.getBounds())
        && view.getLocalBounds().contains(view.inputTestButton.getBounds()));
    check("held input and pending output recovery both remain explicit in settings", view.inputPairPlayback.isVisible()
        && view.systemConnect.isVisible() && !view.inputPairPlayback.getBounds().intersects(view.systemConnect.getBounds()));
    view.displayedHeldEndpoint.reset(); view.pendingDefaultRecovery = {}; view.showSoundSettings(false);
    view.setSize(1440, 940); view.updateControls(); view.resized();
    check("larger main render writes", view.screenshot(evidence.getChildFile("input-main-1440.png")).isEmpty());
    check("entire flow preserves preferences and launches no route or signal", before == juce::JSON::toString(view.preferences())
        && !view.preferencesFile.exists() && !view.route.snapshot().processId && !view.authoring.snapshot().processId
        && !view.inputTest.active() && view.inputTest.poll().processId == 0);
    {
        auto followOwner = std::make_unique<SystemControlView>(false); auto& follow = *followOwner;
        follow.stopTimer(); follow.setSize(1040, 720); follow.preferencesFile = {};
        follow.stateRoot = evidence.getChildFile("not-started-power-preflight");
        const auto scene = graph->session(); follow.session = evidence.getChildFile("power-preflight.aura");
        const bool written = follow.session.replaceWithText(juce::JSON::toString(scene)); follow.updateSessionTitle(scene);
        follow.endpoints = {{L"power-input", L"Receiver", EndpointFlow::capture},
            {L"power-output", L"DAC", EndpointFlow::render}, {L"power-playback", L"Virtual playback", EndpointFlow::render}};
        follow.source.clear(juce::dontSendNotification); follow.output.clear(juce::dontSendNotification);
        follow.source.addItem("Receiver", 1); follow.output.addItem("DAC", 2);
        follow.source.setSelectedId(1, juce::dontSendNotification); follow.output.setSelectedId(2, juce::dontSendNotification);
        follow.mode.setSelectedId(1, juce::dontSendNotification); follow.sampleFormat.setSelectedId(1, juce::dontSendNotification);
        follow.rate.clear(juce::dontSendNotification); follow.rate.addItem("48000", 48000); follow.rate.setSelectedId(48000, juce::dontSendNotification);
        follow.period.clear(juce::dontSendNotification); follow.period.addItem("512", 512); follow.period.setSelectedId(512, juce::dontSendNotification);
        follow.reserve.setSelectedId(7, juce::dontSendNotification); follow.prefill.setSelectedId(8192, juce::dontSendNotification);
        follow.highQualitySrc.setToggleState(false, juce::dontSendNotification);
        follow.exclusiveInput = follow.stereoDownmix = follow.inputPcm24In32 = false; follow.inputPeriodFrames = follow.inputSampleRate = 0;
        follow.inputOptions = {}; follow.inputOptions.supported = true; follow.inputOptions.sampleRate = 48000;
        follow.inputOptions.channels = 2; follow.inputOptions.containerBits = follow.inputOptions.validBits = 32; follow.inputOptions.floatingPoint = true;
        follow.options = {}; follow.options.supported = true; follow.options.sampleRate = 48000; follow.options.periods = {512};
        follow.wiringPlaybackTarget = "power-playback"; follow.systemWiringRequiresPreparation = true;
        int starts = 0; follow.systemOutputReadyAction = [&] { ++starts; };
        follow.updateControls(); follow.resized();
        const auto configuration = juce::JSON::toString(follow.configuration());
        const auto preferences = juce::JSON::toString(follow.preferences()); const auto bytes = follow.session.loadFileAsString();
        check("stopped preparation fixture has valid audio settings and an enabled actual Power", written && follow.validation().isEmpty() && follow.start.isEnabled());
        cases.getLast().getDynamicObject()->setProperty("validation", follow.validation());
        check("the wiring key identifies setup before the preparation step",
            follow.start.getProperties()["auraButtonRole"].toString() == "wiring"
            && follow.start.getButtonText() == juce::String::fromUTF8("设置系统声音")
            && follow.nextAction().contains(follow.start.getButtonText())
            && follow.screenshot(evidence.getChildFile("power-before-wiring-1040.png")).isEmpty());
        follow.start.triggerClick();
        const bool wiring = pump([&] { return follow.inspection == Inspection::wiring; });
        check("actual Power opens the existing preparation panel without preparing or starting", wiring && follow.systemWiring
            && follow.systemWiring->prepare.isVisible() && follow.systemWiring->prepare.isEnabled() && starts == 0
            && !follow.preparedSystemWiring && follow.systemWiringRequiresPreparation && !follow.takeoverRequested
            && follow.systemWiring->prepare.getButtonText() == juce::String::fromUTF8("准备接线")
            && follow.nextAction().contains(juce::String::fromUTF8("点击「准备接线」")));
        check("the setup panel names the visible next step without a duplicate navigation key",
            follow.systemWiring && follow.systemWiring->status.getText().contains(follow.systemWiring->prepare.getButtonText())
            && !follow.feedback.getText().contains(juce::String::fromUTF8("面板中的按钮"))
            && !follow.inspectionReturn.isVisible() && follow.workspaceSystem.isVisible()
            && follow.workspaceSystem.getButtonText() == juce::String::fromUTF8("返回系统输出"));
        check("Power preparation destination renders", follow.screenshot(evidence.getChildFile("power-opens-wiring-1040.png")).isEmpty());
        follow.start.triggerClick();
        auto drained = std::make_shared<bool>(false); juce::MessageManager::callAsync([drained] { *drained = true; });
        check("repeated in-panel Power cannot auto-prepare or start", pump([&] { return *drained; }) && starts == 0 && !follow.preparedSystemWiring
            && follow.inspection == Inspection::wiring && !follow.takeoverRequested);
        check("Power preflight preserves the exact listening configuration and source file", configuration == juce::JSON::toString(follow.configuration())
            && preferences == juce::JSON::toString(follow.preferences()) && bytes == follow.session.loadFileAsString());
        // Existing format-preparation seam: no real endpoint capacity query.
        const bool prepared = follow.prepareSystemWiring([] { return true; });
        check("prepared wiring refers to the visible listen button and ignores a queued hidden setup click",
            prepared && follow.preparedSystemWiringCurrent() && !follow.start.isVisible() && follow.systemWiring
            && follow.systemWiring->listen.isVisible() && follow.nextAction().contains(follow.systemWiring->listen.getButtonText())
            && follow.notice.contains(follow.systemWiring->listen.getButtonText()) && starts == 0);
        follow.start.onClick();
        check("stale setup click cannot use the newly prepared grant", follow.preparedSystemWiringCurrent()
            && !follow.takeoverRequested && !starts && follow.inspection == Inspection::wiring);
        follow.workspaceSystem.onClick();
        check("returning restores the transport key and its matching instructions",
            follow.inspection == Inspection::none && follow.preparedSystemWiringCurrent() && follow.start.isVisible()
            && follow.start.getProperties()["auraButtonRole"].toString() == "power"
            && follow.start.getButtonText() == juce::String::fromUTF8("启动处理")
            && follow.notice.contains(follow.start.getButtonText())
            && follow.nextAction() == juce::String::fromUTF8("接线已准备，按「启动处理」。") && starts == 0
            && follow.screenshot(evidence.getChildFile("power-after-wiring-1040.png")).isEmpty());
        follow.start.triggerClick();
        check("prepared Power still reaches the existing exact-binding start executor", pump([&] { return starts == 1; })
            && follow.takeoverRequested && follow.takeoverTarget == L"power-playback" && !follow.preparedSystemWiring);
        follow.takeoverRequested = false;
        const bool rePrepared = follow.prepareSystemWiring([] { return true; });
        follow.hideInspection(); ++follow.systemOutputBindingRevision; follow.updateControls();
        follow.start.triggerClick();
        check("stale wiring leads back to preparation instead of starting an old binding", rePrepared && pump([&] { return follow.inspection == Inspection::wiring; })
            && starts == 1 && !follow.takeoverRequested && !follow.preparedSystemWiring);
        follow.hideInspection(); follow.closing = true; follow.onPowerPressed();
        check("closing refuses preparation navigation through the direct Power handler", follow.inspection == Inspection::none && starts == 1);
        follow.closing = false; follow.bufferPreparing = true; follow.onPowerPressed();
        check("busy preparation cannot reopen or run another Power action", follow.inspection == Inspection::none && starts == 1);
        follow.bufferPreparing = false;
        check("Power flow creates no real route audio signal or default lease", !follow.route.snapshot().processId && !follow.authoring.snapshot().processId
            && !follow.inputTest.active() && !follow.defaultLease.active() && follow.defaultLease.canClose()
            && !follow.preferencesFile.exists() && bytes == follow.session.loadFileAsString());
        // Production preferences/document/export/import, with synthetic IDs.
        // Recalled capacity is not considered prepared; no audio is opened.
        follow.preferencesFile = evidence.getChildFile("recall/original/settings.json");
        follow.stateRoot = evidence.getChildFile("recall/original/Routes");
        follow.showSystemWiring(); follow.wiringPlaybackTarget.clear();
        if (follow.systemWiring && follow.systemWiring->onPlayback) follow.systemWiring->onPlayback("power-playback");
        const auto persisted = juce::JSON::parse(follow.preferencesFile);
        const auto document = follow.listeningSetupDocument();
        check("explicit WINDOWS selection autosaves and enters the production listening document", persisted["wiringPlaybackTarget"] == juce::var("power-playback")
            && document["wiringPlaybackTarget"] == persisted["wiringPlaybackTarget"] && !follow.preparedSystemWiring && starts == 1);
        const auto profile = evidence.getChildFile("capture-complete.aura-setup");
        const bool preparedForSave = follow.prepareSystemWiring([] { return true; });
        const bool exported = follow.exportListeningSetup(follow.listeningSetupDocument(), profile);
        const auto profileBytes = profile.loadFileAsString(); const auto portable = juce::JSON::parse(profileBytes);
        check("prepared but never started capture setup exports its choice without a preparation grant", preparedForSave && exported
            && portable["wiringPlaybackTarget"] == juce::var("power-playback") && int(portable["schema"]) == 4
            && !portable.hasProperty("preparedSystemWiring") && !portable.hasProperty("takeoverRequested") && starts == 1);
        const auto recalled = [&](const juce::String& name, bool offline = false)
        {
            auto item = std::make_unique<SystemControlView>(false); item->stopTimer(); item->setSize(1040,720);
            item->preferencesFile = evidence.getChildFile("recall/" + name + "/settings.json");
            item->stateRoot = evidence.getChildFile("recall/" + name + "/Routes"); item->endpoints = follow.endpoints;
            if (offline) item->endpoints.erase(item->endpoints.begin()+2);
            item->endpoints.push_back({L"power-second-playback", L"Other playback", EndpointFlow::render});
            item->source.clear(juce::dontSendNotification); item->output.clear(juce::dontSendNotification);
            for (size_t i=0; i<item->endpoints.size(); ++i)
            {
                const auto label = juce::String(item->endpoints[i].name.c_str());
                item->source.addItem(label, int(i)+1);
                if (item->endpoints[i].flow == EndpointFlow::render) item->output.addItem(label, int(i)+1);
            }
            const auto input = follow.inputOptions;
            item->sharedInputQuery = [input](const std::wstring&, EndpointFlow, bool) { return input; };
            item->systemOutputReadyAction = [&] { ++starts; };
            return item;
        };
        auto reopened = recalled("reopened");
        const bool restored = reopened->restorePreferences(persisted); reopened->showSystemWiring();
        check("fresh preference recall keeps all three endpoint choices but requires explicit new preparation", restored
            && reopened->configuration()["sourceId"] == juce::var("power-input") && reopened->configuration()["outputId"] == juce::var("power-output")
            && reopened->wiringPlaybackTarget == "power-playback" && !reopened->preparedSystemWiring && reopened->systemWiringRequiresPreparation
            && !reopened->takeoverRequested && !reopened->lastSystemOutput && starts == 1);
        check("reopened capture wiring displays the retained WINDOWS port and offers preparation", reopened->systemWiring
            && reopened->systemWiring->playback.getText() == "Virtual playback" && reopened->systemWiring->prepare.isEnabled()
            && reopened->screenshot(evidence.getChildFile("reopened-capture-wiring-1040.png")).isEmpty());
        auto imported = recalled("imported"); imported->wiringPlaybackTarget = "power-second-playback";
        const bool opened = imported->importListeningSetup(profile);
        check("actual portable import replaces another profile target and preserves the embedded sound", opened
            && imported->wiringPlaybackTarget == "power-playback" && imported->systemWiringRequiresPreparation && !imported->preparedSystemWiring
            && juce::JSON::toString(juce::JSON::parse(imported->session)) == juce::JSON::toString(portable["embeddedSession"])
            && profile.loadFileAsString() == profileBytes && !imported->takeoverRequested && starts == 1);
        if (portable.isObject())
        {
            auto alternate = portable.clone(); alternate.getDynamicObject()->setProperty("wiringPlaybackTarget","power-second-playback");
            const auto second = evidence.getChildFile("other-playback.aura-setup");
            const bool alternateWritten = second.replaceWithText(juce::JSON::toString(alternate));
            check("switching between valid setups follows each setup exact playback choice", alternateWritten && imported->importListeningSetup(second)
                && imported->wiringPlaybackTarget == "power-second-playback" && !imported->preparedSystemWiring && starts == 1);
            auto legacy = portable.clone(); legacy.getDynamicObject()->removeProperty("wiringPlaybackTarget");
            const auto oldFile = evidence.getChildFile("legacy-capture.aura-setup");
            const bool oldWritten = oldFile.replaceWithText(juce::JSON::toString(legacy));
            const bool oldOpened = oldWritten && imported->importListeningSetup(oldFile); imported->showSystemWiring();
            check("optional-less legacy capture import clears the previous target instead of borrowing it", oldOpened
                && imported->wiringPlaybackTarget.isEmpty() && !imported->preferences().hasProperty("wiringPlaybackTarget")
                && imported->systemWiring && !imported->systemWiring->playback.getSelectedId() && !imported->systemWiring->prepare.isEnabled());
            auto loopback = legacy.clone(); loopback.getDynamicObject()->setProperty("sourceId","power-second-playback");
            loopback.getDynamicObject()->setProperty("sourceMode","loopback");
            const auto renderFile = evidence.getChildFile("render-loopback.aura-setup");
            const bool loopWritten = renderFile.replaceWithText(juce::JSON::toString(loopback));
            const bool loopOpened = loopWritten && imported->importListeningSetup(renderFile); imported->showSystemWiring();
            check("loopback recall derives WINDOWS from INPUT with no inherited capture pairing", loopOpened
                && imported->wiringPlaybackTarget.isEmpty() && imported->sourceFlow() == EndpointFlow::render
                && imported->systemWiring && !imported->systemWiring->playback.isVisible()
                && imported->systemWiring->loopbackTarget.getText().contains("Other playback") && starts == 1);
        }
        else check("exported setup supplies the required recall variants", false);
        auto offline = recalled("offline", true);
        const bool offlineRestored = offline->restorePreferences(persisted); offline->showSystemWiring();
        check("offline playback remains exact remembered intent without selecting a substitute port", offlineRestored
            && offline->wiringPlaybackTarget == "power-playback" && offline->preferences()["wiringPlaybackTarget"] == juce::var("power-playback")
            && offline->systemWiring && !offline->systemWiring->playback.getSelectedId() && !offline->systemWiring->prepare.isEnabled()
            && !offline->preparedSystemWiring && !offline->takeoverRequested && starts == 1);
        const auto intact = juce::JSON::toString(reopened->preferences()); const auto revision = reopened->systemOutputBindingRevision;
        bool rejects = true;
        for (const auto& value : {juce::var(42),juce::var(true),juce::var(juce::String::repeatedString("x",1025)),juce::var("bad\nport"),juce::var("power-input")})
        {
            auto bad = persisted.clone(); bad.getDynamicObject()->setProperty("wiringPlaybackTarget",value);
            rejects &= !reopened->restorePreferences(bad) && juce::JSON::toString(reopened->preferences()) == intact
                && reopened->systemOutputBindingRevision == revision;
        }
        auto conflicting = persisted.clone(); conflicting.getDynamicObject()->setProperty("sourceMode","loopback");
        rejects &= !reopened->restorePreferences(conflicting);
        check("malformed target types length controls and known capture direction reject before mutation", rejects
            && juce::JSON::toString(reopened->preferences()) == intact && !reopened->preferencesFile.exists() && starts == 1);
        imported->wiringPlaybackTarget = "power-playback"; imported->source.setSelectedId(1,juce::dontSendNotification);
        if (imported->source.onChange) imported->source.onChange();
        check("explicit input change clears and autosaves the obsolete playback pairing", imported->wiringPlaybackTarget.isEmpty()
            && !juce::JSON::parse(imported->preferencesFile).hasProperty("wiringPlaybackTarget") && starts == 1);
        auto asio = persisted.clone(); asio.getDynamicObject()->removeProperty("wiringPlaybackTarget");
        asio.getDynamicObject()->setProperty("outputBackend","asio"); asio.getDynamicObject()->setProperty("outputId","");
        asio.getDynamicObject()->setProperty("asioDriverId","missing-recall-driver");
        asio.getDynamicObject()->setProperty("asioLeftChannel",0); asio.getDynamicObject()->setProperty("asioRightChannel",1);
        const bool asioRestored = reopened->restorePreferences(asio);
        check("ASIO recall clears the independent WASAPI draft and preparation state", asioRestored && reopened->asioSelected()
            && reopened->wiringPlaybackTarget.isEmpty() && !reopened->systemWiringRequiresPreparation && !reopened->preparedSystemWiring
            && !reopened->preferences().hasProperty("wiringPlaybackTarget") && starts == 1);
        const auto inactive = [](const SystemControlView& item) { return !item.route.snapshot().processId && !item.authoring.snapshot().processId
            && !item.inputTest.active() && !item.defaultLease.active() && item.defaultLease.canClose() && !item.takeoverRequested; };
        check("complete recall flow starts no audio or default lease and preserves the original sound and profile", inactive(follow)
            && inactive(*reopened) && inactive(*imported) && inactive(*offline) && starts == 1
            && bytes == follow.session.loadFileAsString() && profileBytes == profile.loadFileAsString());
    }
    auto* result = new juce::DynamicObject; result->setProperty("cases", juce::var(cases)); result->setProperty("failed", failed);
    result->setProperty("scope", "Production components, queued Power and real listening preferences/document/export/import; synthetic endpoints, recovery identities and input capacity. Settings opener, successful format preparation and start executor injected; output queries use synthetic IDs. No real audio, default writer, native recovery, physical gesture or device-capacity qualification.");
    return juce::var(result);
}
}
