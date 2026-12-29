#include "ui/SystemControlView.h"
#include "audio/FactoryPresets.h"
#include <memory>
#include <atomic>
#include <stdexcept>

namespace aura
{
juce::var runInstalledIngressUiChecks(const juce::File& evidence)
{
    int count = 0, failed = 0; juce::Array<juce::var> cases;
    auto check = [&](const char* name, bool passed)
    {
        ++count; if (!passed) ++failed;
        auto* entry = new juce::DynamicObject;
        entry->setProperty("name", name); entry->setProperty("passed", passed); cases.add(juce::var(entry));
    };
    // A few individual timings, not a percentile benchmark. The first sample
    // is this process's first query, not a promise of a cold OS/device cache.
    juce::Array<juce::var> discoveryTimings, inputOpenTimings, inputMenuReadyTimings;
    const auto timedDiscovery = [&](const char* phase)
    {
        const auto started=juce::Time::getMillisecondCounterHiRes();
        auto found=queryInstalledIngresses();
        const auto elapsed=juce::Time::getMillisecondCounterHiRes()-started;
        auto* timing=new juce::DynamicObject();timing->setProperty("phase",phase);
        timing->setProperty("wallMs",elapsed);timing->setProperty("error",found.error);
        timing->setProperty("entries",int(found.entries.size()));discoveryTimings.add(juce::var(timing));
        return found;
    };
    const auto actual = timedDiscovery("process-first");
    check("actual local query finds installed driver identities", actual.error == 0 && !actual.entries.empty());
    check("present MEDIA inventory independently finds a known driver without opening a stream",
        actual.knownDriverPresent && queryKnownIngressDrivers() == S_OK);
    auto fx = std::find_if(actual.entries.begin(),actual.entries.end(),[](const auto& item) {return item.kind==InstalledIngressKind::fxSound;});
    auto cable = std::find_if(actual.entries.begin(),actual.entries.end(),[](const auto& item) {return item.kind==InstalledIngressKind::vbCable;});
    check("development machine has actual FxSound and paired VB-CABLE",fx!=actual.entries.end()&&cable!=actual.entries.end());
    juce::Array<juce::var> discovered;
    for(const auto& item:actual.entries)
    {
        auto* row=new juce::DynamicObject();row->setProperty("kind",item.kind==InstalledIngressKind::vbCable?"vbCable"
            :item.kind==InstalledIngressKind::vbCableLoopback?"vbCableLoopback":item.kind==InstalledIngressKind::yourRack?"yourRack":"fxSound");
        row->setProperty("input",juce::String(item.endpoint.id.c_str()));row->setProperty("inputName",juce::String(item.endpoint.name.c_str()));
        row->setProperty("playback",juce::String(item.playback.id.c_str()));row->setProperty("playbackName",juce::String(item.playback.name.c_str()));
        row->setProperty("instance",juce::String(item.instanceId.c_str()));discovered.add(juce::var(row));
        check("discovered family has valid typed direction",item.kind==InstalledIngressKind::vbCable
            ?item.endpoint.flow==EndpointFlow::capture&&item.playback.flow==EndpointFlow::render&&!item.playback.id.empty()&&item.playback.id!=item.endpoint.id
            :item.endpoint.flow==EndpointFlow::render&&item.playback.id.empty());
    }
    auto owner = std::make_unique<SystemControlView>(false); auto& view = *owner;
    view.stopTimer();
    {
        auto control = std::make_unique<SystemControlView>(false);
        control->stopTimer();
        const AudioEndpoint sink{L"test-rack-sink", L"Rack sink", EndpointFlow::render};
        const AudioEndpoint dac{L"test-rack-dac", L"Headphones", EndpointFlow::render};
        control->endpoints = {sink, dac};
        control->source.clear(juce::dontSendNotification);
        control->output.clear(juce::dontSendNotification);
        control->source.addItem("Rack sink", 1);
        control->source.addItem("Headphones", 2);
        control->output.addItem("Rack sink", 1);
        control->output.addItem("Headphones", 2);
        InstalledIngresses discoveredSink;
        discoveredSink.entries.push_back({sink, L"test-instance", {}, InstalledIngressKind::yourRack});
        control->recordInstalledIngresses(discoveredSink);
        control->output.beforePopup();
        check("verified YourRack sink remains selectable as input and is disabled as output in the cabinet",
            control->source.isItemEnabled(1) && !control->output.isItemEnabled(1) && control->output.isItemEnabled(2));
        control->source.setSelectedId(2, juce::dontSendNotification);
        control->output.setSelectedId(1, juce::dontSendNotification);
        const auto advice = control->loopbackFeedbackAdvice();
        check("recalled sink output is refused even with a different input",
            advice.contains(juce::String::fromUTF8("只用于输入"))
            && control->outputSwitchConflictsWithInput("test-rack-sink", control->configuration()));
        control->showSystemWiring();
        bool disabledSink = false;
        if (control->systemWiring)
            for (juce::PopupMenu::MenuItemIterator row(*control->systemWiring->physical.getRootMenu(), true); row.next();)
                disabledSink |= row.getItem().text.contains(juce::String::fromUTF8("仅输入")) && !row.getItem().isEnabled;
        check("wiring marks the own sink input-only and keeps Prepare disabled for a recalled sink",
            disabledSink && control->systemWiring && !control->systemWiring->prepare.isEnabled() && !control->ownsRoute());
    }
    if (cable != actual.entries.end())
    {
        auto passive = std::make_unique<SystemControlView>(false);
        passive->stopTimer();
        passive->defaultOutputs[0] = passive->defaultOutputs[1] = {cable->playback.id, 0, true};
        passive->defaultRolesPending = false;
        const auto before = juce::JSON::toString(passive->preferences());
        passive->startPassiveIngressScan();
        const bool started = bool(passive->passiveIngressScan);
        const auto deadline = GetTickCount64() + 5000;
        while (passive->passiveIngressScan && GetTickCount64() < deadline)
        {
            passive->pollInstalledIngressScan();
            if (passive->passiveIngressScan) Sleep(1);
        }
        check("passive discovery recognizes a real default cable without opening a menu or selecting a device",
            started && !passive->passiveIngressScan && !passive->installedIngressScan
            && !juce::Component::getCurrentlyModalComponent() && !passive->source.getSelectedId()
            && passive->stoppedDefaultRoles().contains(juce::String::fromUTF8("常规 / 媒体"))
            && passive->soundRecovery.isVisible() && passive->soundRecovery.isEnabled()
            && juce::JSON::toString(passive->preferences()) == before && !passive->ownsRoute());
        passive->setSize(1040, 720);
        const auto device = std::find_if(passive->endpoints.begin(), passive->endpoints.end(), [&](const auto& endpoint)
        {
            return endpoint.flow == EndpointFlow::render && !endpoint.name.empty()
                && !passive->confirmedIngressPlaybackIds.contains(juce::String(endpoint.id.c_str()), true);
        });
        if (device != passive->endpoints.end())
        {
            passive->output.setSelectedId(int(device - passive->endpoints.begin()) + 1, juce::dontSendNotification);
            passive->updateControls();
            int panelOpened = 0;
            passive->openSoundSettingsAction = [&] { ++panelOpened; return true; };
            const auto beforeRecovery = juce::JSON::toString(passive->preferences());
            passive->soundRecovery.onClick();
            check("stopped system input opens sound settings from the monitor and names the chosen output",
                passive->soundRecovery.isVisible() && passive->soundRecovery.getBounds() == passive->monitorMatch.getBounds()
                && !passive->monitorMatch.isVisible() && passive->soundRecovery.getButtonText() == juce::String::fromUTF8("打开声音设置…")
                && passive->soundRecovery.getTooltip().contains(juce::String(device->name.c_str()))
                && panelOpened == 1 && !passive->ownsRoute() && juce::JSON::toString(passive->preferences()) == beforeRecovery);
            passive->defaultOutputs[0] = passive->defaultOutputs[1] = passive->defaultOutputs[2] = {device->id, 0, true};
            passive->updateControls();
            check("direct playback status clears on Windows role readback without starting or reopening settings",
                !passive->soundRecovery.isVisible() && passive->monitorMatch.isVisible() && panelOpened == 1
                && !passive->ownsRoute() && juce::JSON::toString(passive->preferences()) == beforeRecovery);
        }
    }
    const auto finishScan = [](SystemControlView& control)
    {
        const auto deadline = GetTickCount64() + 5000;
        while (control.installedIngressScan && GetTickCount64() < deadline)
        {
            control.pollInstalledIngressScan();
            if (control.installedIngressScan) Sleep(1);
        }
        return !control.installedIngressScan;
    };
    const auto setWiringQuery = [&](std::function<InstalledIngresses()> query)
    {
        view.latestInstalledIngresses.reset();
        view.installedIngressQuery = std::move(query);
    };
    const auto finishWiringScan = [&] { return finishScan(view); };
    if (cable != actual.entries.end())
    {
        auto shortcut = std::make_unique<SystemControlView>(false);
        shortcut->stopTimer();
        shortcut->preferencesFile = evidence.getChildFile("windows-ingress-shortcut.json");
        shortcut->setSize(1040, 720);
        auto verified = actual;
        shortcut->recordInstalledIngresses(verified);
        const auto realRoles = queryDefaultRenderEndpoints();
        const auto matching = std::find_if(verified.entries.begin(), verified.entries.end(), [&](const auto& entry)
        {
            return entry.kind == InstalledIngressKind::vbCable && realRoles[0].available && realRoles[1].available
                && !realRoles[0].error && !realRoles[1].error && realRoles[0].id == entry.playback.id && realRoles[1].id == entry.playback.id;
        });
        const auto& target = matching == verified.entries.end() ? *cable : *matching;
        auto expected = realRoles;
        if (matching == verified.entries.end())
        {
            expected[0] = expected[1] = {target.playback.id, 0, true};
            shortcut->defaultRoleQuery = [expected] { return expected; };
        }
        shortcut->defaultOutputs = expected;
        shortcut->defaultRolesPending = false;
        shortcut->showSystemWiring();
        auto* panel = shortcut->systemWiring.get();
        const auto initial = juce::JSON::toString(shortcut->preferences());
        if (panel && shortcut->firstWiringPresentation() == SystemWiringPanel::FirstRoute::chooseOutput)
        {
            // Several physical outputs have no safe winner. The simple row
            // asks for that choice first. Test the shortcut in its detailed row.
            check("multiple outputs keep the verified input in preview and ask for a listening device",
                panel->physical.isVisible() && panel->physical.isEnabled() && panel->input.isVisible()
                && !panel->findInput.isVisible() && !shortcut->source.getSelectedId()
                && !shortcut->output.getSelectedId() && !shortcut->ownsRoute() && !shortcut->takeoverRequested
                && shortcut->screenshot(evidence.getChildFile("choose-windows-listening-output.png")).isEmpty());
            panel->setFormatsExpanded(true);
            shortcut->updateControls();
        }
        const bool pairOffered = shortcut->offeredIngressOutput.isNotEmpty();
        const auto caption = juce::String::fromUTF8(shortcut->canListenToSuggestedWiring() ? "用直通开始监听"
            : pairOffered ? "沿用当前接线" : "沿用 Windows 入口");
        check("a verified ordinary Windows input is offered on the existing wiring button",
            panel && panel->findInput.isEnabled() && panel->findInput.getButtonText() == caption
            && panel->findInput.getTooltip().contains(juce::String(target.playback.name.c_str()))
            && (pairOffered || panel->status.getText().contains(juce::String(target.playback.name.c_str())))
            && !shortcut->source.getSelectedId() && !shortcut->ownsRoute()
            && shortcut->screenshot(evidence.getChildFile("use-windows-ingress.png")).isEmpty());
        if (panel)
        {
            panel->findInput.onClick();
            const bool started = bool(shortcut->installedIngressScan);
            shortcut->defaultOutputs[1] = {L"other-media-output", 0, true};
            const bool finishedAfterRoleChange = finishScan(*shortcut);
            const bool choiceOnly = !panel->findInput.isVisible() && panel->input.isVisible() && panel->input.isEnabled();
            check("a roles change during discovery leaves only an explicit choice and does not fill or save an input",
                finishedAfterRoleChange && started && !shortcut->source.getSelectedId()
                && juce::JSON::toString(shortcut->preferences()) == initial && choiceOnly
                && !shortcut->preparedSystemWiring && !shortcut->ownsRoute());
            shortcut->defaultOutputs = expected;
            panel->setFormatsExpanded(true);
            shortcut->updateControls();
            panel->findInput.onClick();
            const bool realScan = bool(shortcut->installedIngressScan);
            check("one click selects the real cable receiver and its verified playback end without starting",
                finishScan(*shortcut) && realScan && !juce::Component::getCurrentlyModalComponent()
                && shortcut->configuration()["sourceId"] == juce::var(juce::String(target.endpoint.id.c_str()))
                && shortcut->configuration()["sourceMode"] == juce::var("capture")
                && shortcut->wiringPlaybackTarget == juce::String(target.playback.id.c_str())
                && !shortcut->preparedSystemWiring && !shortcut->ownsRoute() && !shortcut->takeoverRequested
                && !panel->findInput.isVisible());
        }
    }
    if (cable != actual.entries.end())
    {
        auto first = std::make_unique<SystemControlView>(false);
        first->stopTimer();
        first->preferencesFile = evidence.getChildFile("first-listening-pair.json");
        first->setSize(1040, 720);
        const auto hardware = std::find_if(first->endpoints.begin(), first->endpoints.end(), [&](const auto& device)
        {
            return device.flow == EndpointFlow::render && device.hardwareBacked && device.id != cable->playback.id;
        });
        check("first listening fixture has a known hardware output", hardware != first->endpoints.end());
        if (hardware != first->endpoints.end())
        {
            const auto expectedOutput = juce::String(hardware->id.c_str());
            auto windows = queryDefaultRenderEndpoints();
            windows[0] = windows[1] = {hardware->id, 0, true};
            first->defaultOutputs = windows;
            first->defaultRolesPending = false;
            first->defaultRoleQuery = [windows] { return windows; };
            InstalledIngresses onlyCable;
            onlyCable.entries.push_back(*cable);
            first->installedIngressQuery = [onlyCable] { return onlyCable; };
            first->recordInstalledIngresses(onlyCable);
            first->showSystemWiring();
            auto& wiring = *first->systemWiring;
            check("first startup previews the playback pin and hardware without switching Windows",
                wiring.showsConnectionPreview() && wiring.connectAndListen.isVisible() && wiring.connectAndListen.isEnabled()
                && wiring.input.getTextWhenNothingSelected() == juce::String(cable->playback.name.c_str())
                && wiring.physical.getTextWhenNothingSelected() == juce::String(hardware->name.c_str())
                && wiring.formatSettings.isVisible() && !first->source.getSelectedId() && !first->output.getSelectedId()
                && !first->ownsRoute() && !first->takeoverRequested
                && first->screenshot(evidence.getChildFile("first-listening-pair-preview.png")).isEmpty());
            wiring.formatSettings.onClick();
            check("expanded setup offers selecting the same pair separately from starting",
                wiring.findInput.isVisible() && wiring.findInput.isEnabled()
                && wiring.findInput.getButtonText() == juce::String::fromUTF8("选用入口与输出")
                && wiring.findInput.getTooltip().contains(juce::String(cable->playback.name.c_str()))
                && wiring.findInput.getTooltip().contains(juce::String(hardware->name.c_str()))
                && wiring.nextControlCueBounds() == wiring.findInput.getBounds().expanded(3) && !wiring.prepare.isVisible()
                && !first->source.getSelectedId() && !first->output.getSelectedId()
                && first->screenshot(evidence.getChildFile("first-listening-pair-details.png")).isEmpty());

            auto changed = windows;
            changed[1] = {L"new-media-destination", 0, true};
            first->defaultRoleQuery = [changed] { return changed; };
            wiring.findInput.onClick();
            check("a changed Windows output during confirmation leaves both fields unselected",
                finishScan(*first) && !first->source.getSelectedId() && !first->output.getSelectedId()
                && !first->ownsRoute() && !first->takeoverRequested);

            first->defaultRoleQuery = [windows] { return windows; };
            first->updateControls();
            wiring.findInput.onClick();
            check("one click selects both endpoints without starting or taking over Windows playback",
                finishScan(*first) && !juce::Component::getCurrentlyModalComponent()
                && first->configuration()["sourceId"] == juce::var(juce::String(cable->endpoint.id.c_str()))
                && first->configuration()["outputId"] == juce::var(expectedOutput)
                && first->wiringPlaybackTarget == juce::String(cable->playback.id.c_str())
                && !first->ownsRoute() && !first->takeoverRequested && first->defaultLease.canClose());
            wiring.formatSettings.onClick();
            // JUCE exposes accessibility handlers only for a native window.
            first->addToDesktop(0);
            first->setVisible(true);
            first->updateControls();
            auto* handler = wiring.input.getAccessibilityHandler();
            auto* value = handler ? handler->getValueInterface() : nullptr;
            check("a verified Windows playback name reaches both selectors and assistive technology without renaming capture",
                first->source.displayText() == juce::String(cable->playback.name.c_str())
                && wiring.input.displayText() == first->source.displayText() && value
                && value->getCurrentValueAsString() == first->source.displayText()
                && first->source.getText().contains(juce::String(cable->endpoint.name.c_str()))
                && wiring.input.getText().contains(juce::String(cable->endpoint.name.c_str()))
                && first->configuration()["sourceId"] == juce::var(juce::String(cable->endpoint.id.c_str())));
            first->setVisible(false);
            first->removeFromDesktop();
        }
    }
    view.stateRoot = evidence.getChildFile("AppState/Routes");
    view.preferencesFile = evidence.getChildFile("AppState/control-settings.json");
    view.mode.setSelectedId(1, juce::dontSendNotification);
    juce::String presetError;auto selectedPreset=makeFactoryPreset("first-listen",presetError);
    if(auto* master=selectedPreset["master"].getDynamicObject())
    { master->setProperty("gainDb",-23.0);master->setProperty("mute",true); }
    const auto presetFile=evidence.getChildFile("selected-before.aura");const auto presetBytes=juce::JSON::toString(selectedPreset);
    const bool presetWritten=presetFile.replaceWithText(presetBytes);view.selectSession(presetFile);
    view.reserve.setSelectedId(16,juce::dontSendNotification);view.prefill.setSelectedId(8192,juce::dontSendNotification);
    check("selection fixture has a real muted preset and custom buffering",presetWritten&&presetError.isEmpty()&&view.session==presetFile
        &&view.stoppedMasterGain()==std::optional<double>(-23.0)&&view.stoppedMasterMute()==std::optional<bool>(true)&&view.reserve.getSelectedId()==16&&view.prefill.getSelectedId()==8192);
    // Windows can already point at a virtual cable. Keep its endpoint out of
    // the output fixture so valid input choices do not trigger loop protection.
    int independentOutput = 0;
    for (size_t n = 0; n < view.endpoints.size(); ++n)
    {
        const auto& endpoint = view.endpoints[n];
        if (endpoint.flow != EndpointFlow::render || !endpoint.hardwareBacked
            || std::any_of(actual.entries.begin(), actual.entries.end(), [&](const auto& ingress)
                { return endpoint.id == ingress.endpoint.id || endpoint.id == ingress.playback.id; }))
            continue;
        if (independentOutput == 0) independentOutput = int(n + 1);
        if (endpoint.id == view.defaultOutputs[0].id) { independentOutput = int(n + 1); break; }
    }
    view.output.setSelectedId(independentOutput, juce::dontSendNotification);
    // Selecting an endpoint without notification deliberately does not prepare its
    // format. Use real support queries and an explicit rate before testing the
    // prepared-intent barrier; do not bypass the production validation gate.
    view.refreshOutput(true);
    const auto selectedOutput = view.output.getSelectedId();
    if (selectedOutput > 0 && size_t(selectedOutput) <= view.endpoints.size())
    {
        const auto mix = queryOutputMixRate(view.endpoints[size_t(selectedOutput-1)].id);
        if (mix.available && !mix.error && view.rate.indexOfItemId(int(mix.sampleRate)) >= 0)
            view.rate.setSelectedId(int(mix.sampleRate),juce::dontSendNotification);
    }
    view.refreshOutput(false,true);
    const auto defaultBeforeManualSelection = view.defaultOutputs;
    view.defaultOutputs[1] = {L"other-media-output", 0, true};
    view.showSystemWiring();
    const auto outputBefore = view.configuration()["outputId"].toString();
    check("fixture has an independent listening output",outputBefore.isNotEmpty());
    if(fx!=actual.entries.end()) setWiringQuery([entry=*fx] {InstalledIngresses found;found.entries.push_back(entry);return found;});
    check("explicit discovery is available in stopped wiring", view.systemWiring && view.systemWiring->input.isEnabled());
    const auto sourceBefore = view.configuration()["sourceId"].toString();
    if (view.systemWiring) view.systemWiring->input.showPopup();
    finishWiringScan();
    auto* soleMenu = juce::Component::getCurrentlyModalComponent();
    check("finding only FxSound still waits for an explicit endpoint selection", soleMenu
        && view.configuration()["sourceId"].toString() == sourceBefore);
    if (soleMenu) soleMenu->exitModalState(1);
    const auto until = GetTickCount64() + 100;
    while (GetTickCount64() < until)
    {
        MSG message{};
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        { if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); } }
        else Sleep(1);
    }
    check("explicit menu choice selects actual discovered FxSound endpoint", fx!=actual.entries.end()
        && view.configuration()["sourceId"].toString() == juce::String(fx->endpoint.id.c_str())
        && view.configuration()["sourceMode"].toString() == "loopback");
    view.defaultOutputs = defaultBeforeManualSelection;
    check("discovery retains output and requires separate wiring preparation",
        view.configuration()["outputId"].toString() == outputBefore && !view.preparedSystemWiring
        && view.systemWiringRequiresPreparation && !view.bufferPreparing
        && !view.ownsRoute() && !view.ownsAuthoring() && !view.controls.connected());
    {
        SystemWiringPanel panel;
        const std::vector<AudioEndpoint> endpoints{{L"ingress", L"Cable"}, {L"speaker", L"Speakers", EndpointFlow::render, true},
            {L"receiver", L"Receiver", EndpointFlow::capture}};
        const auto update = [&](int inputId, const juce::String& playback, const juce::String& current)
        { panel.update(endpoints, inputId, 0, 1, playback, {}, true, false, {}, {}, {}, false, true, current); };
        int notifications = 0;
        panel.onOutput = [&](const auto&) { ++notifications; };
        panel.setSize(940, 490);
        update(3, {}, "speaker");
        panel.showNextControlCue(true);
        check("unpaired capture cues its Windows playback end before listening output",
            panel.nextControlCueBounds() == panel.playback.getBounds().expanded(3)
            && !panel.useCurrentOutput.isVisible() && !panel.prepare.isEnabled() && notifications == 0);
        update(3, "ingress", "speaker");
        panel.showNextControlCue(true);
        check("paired capture cues the current physical Windows output after pairing",
            panel.useCurrentOutput.isVisible()
            && panel.nextControlCueBounds() == panel.useCurrentOutput.getBounds().expanded(3)
            && !panel.prepare.isEnabled() && notifications == 0);
        const int speakerItem = panel.physical.getItemId(0);
        check("confirmed Windows output is listed first without selecting it", panel.physical.getItemText(0)=="Speakers"
            && speakerItem>0 && panel.physical.getSelectedId()==0 && notifications==0);
        update(3, "ingress", "ingress");
        check("hardware stays first when Windows defaults to the disabled paired ingress",
            panel.physical.getItemId(0)==speakerItem && panel.physical.isItemEnabled(speakerItem)
            && panel.physical.getItemText(1)==juce::String::fromUTF8("Cable · 当前入口")
            && !panel.physical.isItemEnabled(panel.physical.getItemId(1)) && !panel.useCurrentOutput.isVisible()
            && panel.physical.getSelectedId()==0 && notifications==0);
        int selectedMode = 0;
        panel.onMode = [&](int choice) { selectedMode = choice; };
        panel.outputMode.setSelectedId(2, juce::sendNotificationAsync);
        update(3, "ingress", "speaker"); // An owner timer refresh before popup delivery.
        const bool pending = panel.outputMode.getSelectedId() == 2;
        panel.outputMode.onChange();
        check("an unchanged wiring refresh preserves the pending mode choice until delivery",
            pending && selectedMode == 2 && panel.outputMode.getSelectedId() == 1);
    }
    if(cable!=actual.entries.end())
    {
        const auto original = *cable;
        {
            auto roles = view.defaultOutputs;
            roles[0] = roles[1] = {original.playback.id, 0, true};
            const juce::ScopedValueSetter<DefaultRenderEndpoints> defaults(view.defaultOutputs, roles);
            const auto markedReceiver = [&]
            {
                const auto menu = view.installedIngressMenu({original});
                for (juce::PopupMenu::MenuItemIterator it(menu); it.next();)
                    if (it.getItem().itemID == 2)
                        return it.getItem().text.contains(juce::String::fromUTF8("Windows 常规 / 媒体"))
                            && it.getItem().isEnabled && !it.getItem().isTicked;
                return false;
            };
            check("the current Windows cable is identified as an available receiver without selecting it", markedReceiver());
            const juce::ScopedValueSetter<bool> pending(view.defaultRolesPending, true);
            check("pending Windows default readback hides the ingress menu annotation", !markedReceiver());
        }
        const auto onePairMenu=view.installedIngressMenu({original});bool directReceiver=false, alternativeLoopback=false;
        for(juce::PopupMenu::MenuItemIterator it(onePairMenu);it.next();)
        {
            const auto& item=it.getItem();
            directReceiver |= item.itemID==2 && !item.subMenu;
            if(item.subMenu)
                for(juce::PopupMenu::MenuItemIterator nested(*item.subMenu);nested.next();)
                    alternativeLoopback |= nested.getItem().itemID==1;
        }
        check("the receiver is directly selectable and loopback remains in other reception modes",directReceiver&&alternativeLoopback);
        setWiringQuery([original] {InstalledIngresses found;found.entries.push_back(original);return found;});
        const auto beforeModeChoice=juce::JSON::toString(view.preferences());
        view.systemWiring->input.showPopup();
        finishWiringScan();
        check("a single discovered VB pair waits for an explicit reception choice",juce::JSON::toString(view.preferences())==beforeModeChoice);
        juce::PopupMenu::dismissAllActiveMenus();
        view.installedIngressSelection({original})(0);
        check("cancelling reception choice retains the current configuration",juce::JSON::toString(view.preferences())==beforeModeChoice);
        const auto beforeLoopback=view.configuration();const auto presetBefore=view.session;
        view.installedIngressSelection({original})(1);
        const auto loopback=view.configuration();
        check("explicit VB loopback uses the recognized playback as INPUT and Windows target",loopback["sourceId"].toString()==juce::String(original.playback.id.c_str())
            &&loopback["sourceMode"].toString()=="loopback"&&view.wiringPlaybackTarget.isEmpty()&&!view.exclusiveInput
            &&view.inputSampleRate==0&&view.inputPeriodFrames==0&&!view.inputPcm24In32);
        bool outputSettingsKept=true;
        for(const auto* key:{"outputId","outputMode","sampleRate","outputFormat","periodFrames","workerQuanta","prefillFrames","integerDither"})
            outputSettingsKept &= loopback[key]==beforeLoopback[key];
        check("loopback choice preserves output configuration and preset without preparing or opening audio",outputSettingsKept
            &&view.session==presetBefore&&!view.preparedSystemWiring&&!view.ownsRoute()&&!view.ownsAuthoring()&&!view.defaultLease.active());
        check("selected loopback wiring renders",view.screenshot(evidence.getChildFile("wiring-loopback.png")).isEmpty());
        const auto mixedMenu=view.installedIngressMenu(actual.entries);int loopbackId=0,receiverId=0;
        const auto cableLabel=juce::String::fromUTF8("VB-CABLE · ")+juce::String(original.playback.name.c_str());
        for(juce::PopupMenu::MenuItemIterator it(mixedMenu,true);it.next();)
        {
            const auto& item=it.getItem();
            if(item.text.startsWith(cableLabel+" · ") && item.text.endsWith(juce::String::fromUTF8(" · 播放端回采")))loopbackId=item.itemID;
            if(item.text.startsWith(cableLabel+" · ") && item.text.endsWith(juce::String::fromUTF8(" · 录音端接收")))receiverId=item.itemID;
        }
        const auto chooseDisplayed=view.installedIngressSelection(actual.entries);
        chooseDisplayed(loopbackId);
        check("displayed mixed-provider loopback action selects its own exact playback",loopbackId>0
            &&view.configuration()["sourceId"].toString()==juce::String(original.playback.id.c_str())
            &&view.configuration()["sourceMode"].toString()=="loopback");
        const auto afterDisplayedLoopback=juce::JSON::toString(view.preferences());chooseDisplayed(receiverId);
        check("a completed displayed menu callback cannot choose a second reception mode",juce::JSON::toString(view.preferences())==afterDisplayedLoopback);
        view.installedIngressSelection(actual.entries)(receiverId);
        check("displayed mixed-provider recording action selects its own exact pair",receiverId>0&&receiverId!=loopbackId
            &&view.configuration()["sourceId"].toString()==juce::String(original.endpoint.id.c_str())
            &&view.configuration()["sourceMode"].toString()=="capture"&&view.wiringPlaybackTarget==juce::String(original.playback.id.c_str()));
        const InstalledIngress renderOnly{original.playback, original.instanceId, {}, InstalledIngressKind::vbCableLoopback};
        const auto fallbackMenu = view.installedIngressMenu({renderOnly});
        int fallbackChoice = 0;
        bool offersCapture = false;
        for (juce::PopupMenu::MenuItemIterator it(fallbackMenu); it.next();)
        {
            const auto& item = it.getItem();
            if (item.itemID == 1 && item.isEnabled && item.text.startsWith(cableLabel)
                && item.text.endsWith(juce::String::fromUTF8(" · 共享回采"))) fallbackChoice = item.itemID;
            offersCapture |= item.itemID == 2;
        }
        view.installedIngressSelection({renderOnly})(fallbackChoice);
        check("verified VB playback alone offers shared loopback and selects the same render endpoint without opening audio",
            fallbackChoice > 0 && !offersCapture && view.configuration()["sourceMode"].toString() == "loopback"
            && view.configuration()["sourceId"].toString() == juce::String(original.playback.id.c_str())
            && view.wiringPlaybackTarget.isEmpty() && !view.exclusiveInput
            && view.configuration()["outputId"].toString() == outputBefore && !view.ownsRoute() && !view.defaultLease.active());
        view.installedIngressSelection({original})(2);
        check("actual VB pair selects capture input and Windows render intent",view.configuration()["sourceId"].toString()==juce::String(original.endpoint.id.c_str())
            &&view.configuration()["sourceMode"].toString()=="capture"&&view.wiringPlaybackTarget==juce::String(original.playback.id.c_str()));
        check("VB selection leaves output and reception mode untouched",view.configuration()["outputId"].toString()==outputBefore
            &&!view.exclusiveInput&&!view.preparedSystemWiring&&!view.ownsRoute()&&!view.ownsAuthoring());
        view.setSize(1040,720);
        auto verified = actual;
        view.recordInstalledIngresses(verified);
        view.updateControls();
        const auto pairedPreferences = juce::JSON::toString(view.preferences());
        check("a driver-confirmed capture pair stays visible in the route without a redundant selector",
            !view.systemWiring->playback.isVisible() && !view.systemWiring->reception.isVisible()
            && view.systemWiring->outputMode.isVisible()
            && !view.systemWiring->outputMode.getBounds().intersects(view.systemWiring->formatSettings.getBounds())
            && view.systemWiring->formatSettings.getButtonText().contains(juce::String::fromUTF8("接口设置"))
            && view.systemWiring->chain.getText().startsWith(juce::String::fromUTF8("Windows  →  ")
                + juce::String(original.playback.name.c_str()) + juce::String::fromUTF8("  →  "))
            && view.systemWiring->chain.getTooltip().contains(juce::String(original.playback.name.c_str()))
            && view.systemWiring->chain.getTooltip().contains(juce::String(original.endpoint.name.c_str()))
            && view.screenshot(evidence.getChildFile("wiring-verified-pair.png")).isEmpty());
        view.systemWiring->formatSettings.onClick();
        check("interface settings restore the exact editable playback choice without changing the route",
            view.systemWiring->playback.isVisible() && view.systemWiring->playback.isEnabled()
            && view.systemWiring->playback.getText() == juce::String(original.playback.name.c_str())
            && juce::JSON::toString(view.preferences()) == pairedPreferences && !view.ownsRoute());
        auto& reception=view.systemWiring->reception;
        check("wiring exposes the requested reception and separate query on the same page",reception.isVisible()&&reception.isEnabled()
            &&reception.getButtonText().contains(juce::String::fromUTF8("输入请求"))
            &&reception.getButtonText().contains(juce::String::fromUTF8("共享接收"))
            &&reception.getButtonText().contains(juce::String::fromUTF8("查询"))
            &&!reception.getButtonText().contains(juce::String::fromUTF8("实际")));
        const auto receptionBounds=reception.getBounds();
        check("minimum wiring layout keeps reception clear of endpoint rows and preparation actions",view.systemWiring->getLocalBounds().contains(receptionBounds)
            &&!receptionBounds.intersects(view.systemWiring->input.getBounds())&&!receptionBounds.intersects(view.systemWiring->playback.getBounds())
            &&!receptionBounds.intersects(view.systemWiring->outputMode.getBounds())&&!receptionBounds.intersects(view.systemWiring->choosePreset.getBounds())
            &&!view.systemWiring->status.getBounds().intersects(view.systemWiring->prepare.getBounds()));
        const auto beforeReceptionMenu=juce::JSON::toString(view.preferences());
        reception.onClick();juce::PopupMenu::dismissAllActiveMenus();
        check("reception screen opens its existing menu without leaving wiring or changing settings",view.inspection==SystemControlView::Inspection::wiring
            &&!view.advancedSettingsOpen&&juce::JSON::toString(view.preferences())==beforeReceptionMenu);
        const auto receptionAction=[&] {return view.wiringReceptionSelection(view.inputReceptionMenu(false));};
        const auto packed48 = queryExclusiveInputOptions(original.endpoint.id, 48000, false);
        const bool container32 = !packed48.supported;
        receptionAction()(container32 ? 30 : 21);
        check("inline reception chooses the existing exclusive request without starting audio",view.exclusiveInput&&view.inputPcm24In32==container32
            &&reception.getButtonText().contains(juce::String::fromUTF8("独占"))&&view.inspection==SystemControlView::Inspection::wiring
            &&!view.ownsRoute()&&!view.defaultLease.active());
        receptionAction()(container32 ? 33 : 24);
        auto& rateControl = view.systemWiring->receptionRate;
        view.addToDesktop(0); view.setVisible(true);
        const auto pump = [](const auto& done, DWORD budget)
        {
            const auto deadline = GetTickCount64() + budget;
            while (!done() && GetTickCount64() < deadline)
            {
                MSG message{};
                if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                { if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); } }
                else Sleep(1);
            }
            return done();
        };
        rateControl.onClick();
        const bool querying = bool(view.requestedInputRateMenu) && rateControl.getButtonText().contains(juce::String::fromUTF8("查询中"));
        const bool returned = pump([&] { view.pollInputRateMenu(); return !view.requestedInputRateMenu; }, 4000);
        bool pressed = false;
        if (querying && returned)
            if (auto* menu = juce::Component::getCurrentlyModalComponent())
                for (auto* row : menu->getChildren())
                    if (auto* accessible = row->getAccessibilityHandler(); row->isEnabled() && accessible && accessible->getTitle() == "48.0 kHz")
                    { pressed = accessible->getActions().invoke(juce::AccessibilityActionType::press); break; }
        const bool updated = pressed && pump([&] { return view.inputSampleRate == 48000; }, 2000);
        const auto savedRate = juce::JSON::parse(view.preferencesFile);
        const bool directRateSaved = updated && view.inputPeriodFrames == 1024 && rateControl.getButtonText().contains("48.0 kHz")
            && !reception.getBounds().intersects(rateControl.getBounds()) && reception.getButtonText().contains("1024")
            && int(savedRate["inputSampleRate"]) == 48000 && int(savedRate["inputPeriodFrames"]) == 1024 && !view.ownsRoute();
        check("inline rate and buffer persist after a real supported-rate menu selection", directRateSaved);
        if (directRateSaved) evidence.getChildFile("wiring-selected-input.json").replaceWithText(juce::JSON::toString(view.configuration()));
        juce::PopupMenu::dismissAllActiveMenus();
        view.setVisible(false); view.removeFromDesktop(); view.refreshInput(false); view.updateControls();
        check("exclusive reception request and query render on minimum wiring",view.screenshot(evidence.getChildFile("wiring-reception-exclusive.png")).isEmpty());
        // Capacity admission is emulated only here; this tests the GUI's old-intent barrier, not hardware preparation.
        check("reception barrier fixture has a fully valid queried configuration",view.validation().isEmpty());
        const bool preparedForReception=view.prepareSystemWiring([] {return true;});receptionAction()(20);
        check("changed reception revokes a prepared intent and requires preparation again",preparedForReception
            &&!view.preparedSystemWiringCurrent()&&view.systemWiringRequiresPreparation&&!view.preparedSystemWiring
            &&!view.exclusiveInput&&!view.inputSampleRate&&!view.inputPeriodFrames);
        const bool preparedUnchanged=view.prepareSystemWiring([] {return true;});receptionAction()(20);
        check("unchanged reception keeps a valid prepared intent",preparedUnchanged&&view.preparedSystemWiringCurrent());
        auto cancelledReception=receptionAction();cancelledReception(0);cancelledReception(999999);
        check("cancelled reception menu preserves configuration and readiness",view.preparedSystemWiringCurrent()&&!view.systemWiringRequiresPreparation);
        auto offpageReception=receptionAction();const auto beforeOffpage=juce::JSON::toString(view.preferences());view.hideInspection();offpageReception(21);
        check("delayed reception action cannot apply off the wiring page",juce::JSON::toString(view.preferences())==beforeOffpage);
        view.showSystemWiring();auto busyReception=receptionAction();view.bufferPreparing=true;busyReception(21);view.bufferPreparing=false;
        check("reception action rechecks current operation ownership",juce::JSON::toString(view.preferences())==beforeOffpage);
        auto staleRequest=receptionAction();receptionAction()(21);const auto afterExclusive=juce::JSON::toString(view.preferences());staleRequest(20);
        check("an older request menu cannot overwrite a newly selected reception",view.exclusiveInput&&juce::JSON::toString(view.preferences())==afterExclusive);
        auto staleSource=receptionAction();view.systemWiring->onInput(juce::String(original.playback.id.c_str()),EndpointFlow::render);
        const auto afterLoopback=juce::JSON::toString(view.preferences());staleSource(21);
        const auto loopbackReception = view.inputReceptionMenu(false);
        juce::Array<int> loopbackChoices;
        for (juce::PopupMenu::MenuItemIterator item(loopbackReception); item.next();)
            if (item.getItem().isEnabled) loopbackChoices.add(item.getItem().itemID);
        check("a receiver menu cannot apply to a later loopback input",!view.exclusiveInput&&juce::JSON::toString(view.preferences())==afterLoopback
            && view.sourceFlow() == EndpointFlow::render && reception.isEnabled()
            && reception.getButtonText().contains(juce::String::fromUTF8("播放端回采"))
            && loopbackChoices == juce::Array<int>{20, 40});
        view.installedIngressSelection({original})(2);
        const auto savedInputOptions=view.inputOptions;view.inputOptions={};view.updateControls();
        check("unknown input query stays explicit and reception remains adjustable",reception.isEnabled()
            &&reception.getButtonText().contains(juce::String::fromUTF8("查询未通过"))&&!reception.getButtonText().contains("0.0"));
        view.inputOptions=savedInputOptions;view.updateControls();
        check("shared reception request and query render on minimum wiring",view.screenshot(evidence.getChildFile("wiring-reception-shared.png")).isEmpty());
        const auto selectedPair=juce::JSON::toString(view.preferences());
        auto missing=original;missing.playback.id=L"not-an-active-endpoint";
        setWiringQuery([missing] {InstalledIngresses found;found.entries.push_back(missing);return found;});view.systemWiring->input.showPopup();finishWiringScan();juce::PopupMenu::dismissAllActiveMenus();
        view.installedIngressSelection({missing})(2);view.installedIngressSelection({missing})(1);
        check("missing paired render rejects without partial selection",juce::JSON::toString(view.preferences())==selectedPair);
        auto wrong=original;wrong.playback.flow=EndpointFlow::capture;
        setWiringQuery([wrong] {InstalledIngresses found;found.entries.push_back(wrong);return found;});view.systemWiring->input.showPopup();finishWiringScan();juce::PopupMenu::dismissAllActiveMenus();
        view.installedIngressSelection({wrong})(2);view.installedIngressSelection({wrong})(1);
        check("wrong playback direction rejects without partial selection",juce::JSON::toString(view.preferences())==selectedPair);
        auto feedback=original;feedback.playback.id=std::wstring(outputBefore.toWideCharPointer());
        setWiringQuery([feedback] {InstalledIngresses found;found.entries.push_back(feedback);return found;});view.systemWiring->input.showPopup();finishWiringScan();juce::PopupMenu::dismissAllActiveMenus();
        view.installedIngressSelection({feedback})(2);view.installedIngressSelection({feedback})(1);
        check("physical output cannot become paired Windows input",juce::JSON::toString(view.preferences())==selectedPair);
        auto wrongReceiver=original;wrongReceiver.endpoint.flow=EndpointFlow::render;
        view.installedIngressSelection({wrongReceiver})(1);view.installedIngressSelection({wrongReceiver})(2);
        check("both choices reject a malformed receiver direction without partial selection",juce::JSON::toString(view.preferences())==selectedPair);
        view.installedIngressSelection({original})(3);view.installedIngressSelection({original})(-1);
        if(fx!=actual.entries.end())view.installedIngressSelection({*fx})(2);
        check("unoffered and invalid reception IDs cannot select an input",juce::JSON::toString(view.preferences())==selectedPair);
        view.exclusiveInput=true;view.inputPeriodFrames=0;view.inputSampleRate=48000;view.inputPcm24In32=false;
        view.installedIngressSelection({original})(2);
        check("explicit recording reception preserves a user's exclusive clock and container request",view.exclusiveInput
            &&view.inputSampleRate==48000&&view.inputPeriodFrames==0&&!view.inputPcm24In32
            &&view.configuration()["sourceMode"].toString()=="capture"&&view.wiringPlaybackTarget==juce::String(original.playback.id.c_str()));
        check("both mode selections retain actual preset bytes MASTER mute and custom reserve",view.session==presetFile
            &&presetFile.loadFileAsString()==presetBytes&&view.stoppedMasterGain()==std::optional<double>(-23.0)&&view.stoppedMasterMute()==std::optional<bool>(true)
            &&view.reserve.getSelectedId()==16&&view.prefill.getSelectedId()==8192);
        const auto beforeDismiss=juce::JSON::toString(view.preferences());view.systemWiring->input.showPopup();finishWiringScan();juce::PopupMenu::dismissAllActiveMenus();
        check("rediscovering a configured exclusive receiver does not silently switch its mode",juce::JSON::toString(view.preferences())==beforeDismiss);
        const auto delayed=view.installedIngressSelection({original});view.hideInspection();delayed(1);
        check("delayed mode selection cannot apply outside the wiring page",juce::JSON::toString(view.preferences())==beforeDismiss);
        view.showSystemWiring();
        view.output.setSelectedId(0,juce::dontSendNotification);view.rememberedOutput.clear();
        setWiringQuery([original] {InstalledIngresses found;found.entries.push_back(original);return found;});view.systemWiring->input.showPopup();finishWiringScan();juce::PopupMenu::dismissAllActiveMenus();
        view.installedIngressSelection({original})(2);
        check("pair can be selected before choosing OUTPUT",view.configuration()["outputId"].toString().isEmpty()
            &&view.wiringPlaybackTarget==juce::String(original.playback.id.c_str())&&!view.preparedSystemWiring);
        const auto oldSession=view.session;
        // The format query can still be in flight after the pair is picked.
        // Exercise the actual ID check only once the panel has finished scanning.
        const auto queryDeadline = GetTickCount64() + 6000;
        while ((view.requestedInputFormatScan || view.requestedOutputRateScan) && GetTickCount64() < queryDeadline)
        {
            view.pollInputFormatScan(); view.pollOutputRateScan();
            Sleep(1);
        }
        check("choosing a pair with no final output finishes the format scan before preparation",
            !view.deviceQueriesPending() && view.systemWiringEditable() && view.configuration()["outputId"].toString().isEmpty());
        // Reach the real ID gate; this placeholder is never parsed or prepared.
        view.session=evidence.getChildFile("selection-gate-placeholder.aura");view.session.replaceWithText("{}");
        bool preparationCalled=false;
        const bool accepted=view.prepareSystemWiring([&] {preparationCalled=true;return true;});
        check("unset OUTPUT fails actual ID gate before preparing audio",
            !accepted && !preparationCalled && !view.preparedSystemWiring && !view.ownsRoute());
        check("a selected input with no output asks only for the missing listening device",
            view.notice.contains(juce::String::fromUTF8("请在「输出」选择耳机、扬声器或 DAC"))
            && view.wiringPlaybackTarget==juce::String(original.playback.id.c_str())
            && view.configuration()["outputId"].toString().isEmpty());
        view.session=oldSession;
        for(size_t n=0;n<view.endpoints.size();++n) if(juce::String(view.endpoints[n].id.c_str())==outputBefore) view.output.setSelectedId(int(n+1),juce::dontSendNotification);
        view.systemWiring->input.showPopup();finishWiringScan();juce::PopupMenu::dismissAllActiveMenus();view.installedIngressSelection({original})(2);
    }
    bool screenshotSaved = false;
    if (view.systemWiring)
    {
        const auto image = view.systemWiring->createComponentSnapshot(view.systemWiring->getLocalBounds(), true, 1.5f);
        juce::FileOutputStream stream(evidence.getChildFile("wiring.png")); juce::PNGImageFormat png;
        screenshotSaved = stream.openedOk() && png.writeImageToStream(image, stream);
    }
    const auto selected = juce::JSON::toString(view.preferences());
    const auto queries = std::make_shared<std::atomic<int>>(0);
    setWiringQuery([] { InstalledIngresses partial; partial.unavailable = 1; return partial; });
    view.systemWiring->input.showPopup();
    check("inconclusive empty discovery allows retry when wiring input is reopened",
        finishWiringScan() && !view.latestInstalledIngresses);
    juce::PopupMenu::dismissAllActiveMenus();
    view.installedIngressQuery = [queries] { ++*queries; return InstalledIngresses{}; };
    view.systemWiring->input.showPopup();
    check("empty wiring discovery retains manual selection", finishWiringScan() && *queries == 1
        && juce::JSON::toString(view.preferences()) == selected);
    const auto hasHelp = [](const juce::Component* menu)
    {
        if (menu)
            for (auto* item : menu->getChildren())
                if (const auto* handler = item->getAccessibilityHandler(); handler
                    && handler->getTitle() == juce::String::fromUTF8("如何添加系统声音入口…")) return true;
        return false;
    };
    check("empty wiring discovery offers setup help without opening it",
        hasHelp(juce::Component::getCurrentlyModalComponent()) && view.systemWiring->input.customPopupVisible()
        && view.inspection == SystemControlView::Inspection::wiring);
    juce::PopupMenu::dismissAllActiveMenus();
    view.bufferPreparing = true; view.systemWiring->input.showPopup(); view.bufferPreparing = false;
    check("simulated busy preparation does not query or change selection", !view.installedIngressScan && *queries == 1
        && juce::JSON::toString(view.preferences()) == selected);
    setWiringQuery([]() -> InstalledIngresses { throw std::runtime_error("simulated query failure"); });
    view.systemWiring->input.showPopup();
    check("simulated query exception restores editable state and retains selection",
        finishWiringScan() && !view.bufferPreparing && view.systemWiringEditable() && juce::JSON::toString(view.preferences()) == selected);
    juce::PopupMenu::dismissAllActiveMenus();
    view.updateControls();
    if(actual.entries.size()>1)
    {
        const auto beforeMenu=juce::JSON::toString(view.preferences());
        setWiringQuery([actual] {return actual;});view.systemWiring->input.showPopup();finishWiringScan();
        check("multiple actual ingress choices do not auto-select a route",juce::JSON::toString(view.preferences())==beforeMenu);
        juce::PopupMenu::dismissAllActiveMenus();
    }
    {
        // Hold the worker while exercising real navigation on the message
        // thread. Only the shared gate and value result outlive this scope.
        struct Gate { std::atomic<int> calls{0}; std::atomic<bool> release{false}; };
        const auto gate = std::make_shared<Gate>();
        setWiringQuery([gate, actual]
        {
            ++gate->calls;
            while (!gate->release.load()) Sleep(1);
            return actual;
        });
        const auto beforeScan = juce::JSON::toString(view.preferences());
        view.systemWiring->input.showPopup();
        const auto activeScan = view.installedIngressScan;
        const bool editableDuringScan = activeScan && view.systemWiring->input.isEnabled()
            && view.systemWiring->physical.isEnabled() && !view.systemWiring->findInput.isEnabled() && !view.bufferPreparing;
        view.systemWiring->input.showPopup();
        const bool singleScan = view.installedIngressScan == activeScan;
        view.hideInspection();
        view.showSystemWiring();
        gate->release = true;
        check("slow ingress discovery keeps selectors and navigation available and coalesces duplicate clicks",
            finishWiringScan() && editableDuringScan && singleScan && gate->calls == 1);
        check("returning to wiring cannot show a result from the abandoned visit",
            !view.installedIngressScan && !juce::Component::getCurrentlyModalComponent()
            && view.systemWiring->input.isEnabled() && juce::JSON::toString(view.preferences()) == beforeScan);
        gate->release = false;
        view.systemWiring->input.showPopup();
        const bool catalogScan = bool(view.installedIngressScan);
        view.recordEndpointChanges(EndpointNotifications::deviceListChanged, GetTickCount64());
        gate->release = true;
        check("device change revokes a lookup before the debounced catalog refresh",
            finishWiringScan() && catalogScan && !juce::Component::getCurrentlyModalComponent()
            && juce::JSON::toString(view.preferences()) == beforeScan);
        view.endpointChangesPending = view.endpointDeviceListChangesPending = false;
        view.installedIngressQuery = queryInstalledIngresses;
        view.systemWiring->input.showPopup();
        check("the background native discovery presents actual installed candidates without selecting them",
            finishWiringScan() && juce::Component::getCurrentlyModalComponent()
            && juce::JSON::toString(view.preferences()) == beforeScan);
        const auto openEpoch = view.installedIngressMenuEpoch;
        view.recordEndpointChanges(EndpointNotifications::propertiesChanged, GetTickCount64());
        check("ordinary metadata updates preserve the open wiring chooser and its selections",
            view.ingressPropertyRefresh && view.installedIngressPopup && view.installedIngressPopup->isVisible()
            && view.installedIngressMenuEpoch == openEpoch && juce::JSON::toString(view.preferences()) == beforeScan);
        view.recordEndpointChanges(EndpointNotifications::propertiesChanged | EndpointNotifications::streamConfigurationChanged,
            GetTickCount64());
        check("a stream format change still immediately retires the wiring chooser",
            !view.installedIngressPopup && view.installedIngressMenuEpoch != openEpoch && view.endpointChangesPending
            && juce::JSON::toString(view.preferences()) == beforeScan);
        view.pollEndpointChanges(GetTickCount64());
        check("the deferred metadata refresh rejoins stopped device discovery",
            !view.ingressPropertyRefresh && view.endpointChangesPending);
        view.endpointChangesPending = false;
        juce::PopupMenu::dismissAllActiveMenus();
        const auto afterClose = view.installedIngressSelection(actual.entries,
            SystemControlView::InstalledIngressOrigin::wiring, false, view.endpoints);
        const auto closedEpoch = view.installedIngressMenuEpoch;
        view.recordEndpointChanges(EndpointNotifications::propertiesChanged, GetTickCount64(), true);
        check("metadata arriving after the input popup closes preserves the pending choice",
            view.ingressPropertyRefresh && !view.installedIngressPopup && !view.endpointChangesPending
            && view.installedIngressMenuEpoch == closedEpoch && juce::JSON::toString(view.preferences()) == beforeScan);
        view.recordEndpointChanges(EndpointNotifications::propertiesChanged | EndpointNotifications::deviceListChanged,
            GetTickCount64(), true);
        afterClose(1);
        check("a real catalog change still cancels the queued choice even during menu completion",
            view.installedIngressMenuEpoch != closedEpoch && view.endpointDeviceListChangesPending
            && juce::JSON::toString(view.preferences()) == beforeScan && !view.ownsRoute() && !view.takeoverRequested);
        view.pollEndpointChanges(GetTickCount64());
        view.endpointChangesPending = view.endpointDeviceListChangesPending = false;
    }
    juce::var nativePreparation;
    {
        const auto candidate = std::find_if(actual.entries.begin(), actual.entries.end(), [&](const InstalledIngress& item)
        {
            return item.playback.flow == EndpointFlow::render && !item.playback.id.empty()
                && !outputBefore.equalsIgnoreCase(juce::String(item.playback.id.c_str()));
        });
        if (candidate != actual.entries.end())
        {
            view.systemWiring->onInput(juce::String(candidate->playback.id.c_str()), EndpointFlow::render);
            view.rate.setSelectedId(0, juce::dontSendNotification);
            view.period.setSelectedId(0, juce::dontSendNotification);
            const auto started = juce::Time::getMillisecondCounterHiRes();
            view.systemWiring->onPrepare();
            const auto dispatched = juce::Time::getMillisecondCounterHiRes();
            const bool pending = bool(view.wiringPreparationJob) && !view.start.isEnabled();
            const auto deadline = GetTickCount64() + 10000;
            while (view.wiringPreparationJob && GetTickCount64() < deadline)
            {
                view.pollWiringPreparation();
                if (view.wiringPreparationJob) Sleep(1);
            }
            const bool prepared = !view.wiringPreparationJob && view.preparedSystemWiringCurrent()
                && !view.ownsRoute() && !view.ownsAuthoring() && view.defaultLease.canClose()
                && !view.takeoverRequested && view.configuration()["outputId"].toString() == outputBefore
                && view.session == presetFile;
            const auto capacity = prepared ? view.preparedSystemWiring->outputCapacity : std::optional<OutputCapacity>{};
            const bool exact = capacity && capacity->supported && !capacity->error && capacity->bufferFrames
                && !capacity->exclusive && !capacity->raw && capacity->validBits && capacity->containerBits >= capacity->validBits;
            check("background preparation obtains actual shared output capacity and returns stopped",
                pending && prepared && exact && view.start.isEnabled()
                && view.systemWiring->status.getText().contains(juce::String::fromUTF8("设备缓冲")));
            const auto streamFormat = !exact ? juce::String() : capacity->floatingPoint ? "FLOAT" + juce::String(capacity->validBits)
                : "PCM" + juce::String(capacity->validBits) + (capacity->validBits == capacity->containerBits
                    ? juce::String() : "/" + juce::String(capacity->containerBits));
            check("the stopped output displays the initialized client format in both readouts",
                exact && view.systemWiring->status.getText().contains(juce::String::fromUTF8("流格式 ") + streamFormat)
                && view.outputActivity.getText().startsWith(juce::String::fromUTF8("已准备"))
                && view.outputActivity.getText().contains(streamFormat)
                && view.outputActivity.getTooltip().contains(juce::String::fromUTF8("尚未开机")));
            const auto rateLabel = [](uint32_t hz) { return juce::String(hz / 1000.0, 1) + " kHz"; };
            check("prepared wiring identifies the queried input and initialized output rates together",
                exact && view.inputOptions.sampleRate && view.systemWiring->status.getText().contains(
                    juce::String::fromUTF8("输入 ") + rateLabel(view.inputOptions.sampleRate)
                    + juce::String::fromUTF8(" → 输出 ") + rateLabel(capacity->sampleRate)));
            auto* observation = new juce::DynamicObject;
            observation->setProperty("dispatchMs", dispatched - started);
            observation->setProperty("completionMs", juce::Time::getMillisecondCounterHiRes() - started);
            observation->setProperty("prepared", prepared);
            observation->setProperty("notice", view.notice);
            observation->setProperty("configuration", view.configuration());
            if (capacity)
            {
                observation->setProperty("exclusive", capacity->exclusive);
                observation->setProperty("rawRequested", capacity->raw);
                observation->setProperty("requestedPeriodFrames", int(capacity->requestedPeriodFrames));
                observation->setProperty("actualPeriodFrames", int(capacity->actualPeriodFrames));
                observation->setProperty("bufferFrames", int(capacity->bufferFrames));
                observation->setProperty("validBits", int(capacity->validBits));
                observation->setProperty("containerBits", int(capacity->containerBits));
                observation->setProperty("floatingPoint", capacity->floatingPoint);
                observation->setProperty("mainOutputReadout", view.outputActivity.getText());
                observation->setProperty("preparationReadout", view.systemWiring->status.getText());
                observation->setProperty("screenshotError", view.screenshot(evidence.getChildFile("prepared-native-output.png")));

                auto& wiring = *view.systemWiring;
                const auto original = view.getLocalBounds();
                const bool originallyExpanded = wiring.outputFormatControlsVisible();
                const auto beforeResize = juce::JSON::toString(view.configuration());
                wiring.setFormatsExpanded(true);
                bool clear = true, preparedAtEverySize = true;
                for (const int height : {590, 620, 680, 720})
                {
                    view.setSize(1040, height);
                    const auto listen = view.getLocalArea(&wiring, wiring.listen.getBounds());
                    clear &= wiring.chain.getHeight() >= 28 && wiring.status.getHeight() >= 42
                        && wiring.chain.getBottom() + 8 <= wiring.status.getY()
                        && wiring.status.getBottom() < wiring.listen.getY()
                        && wiring.getLocalBounds().contains(wiring.listen.getBounds()) && listen.getBottom() < view.start.getY();
                    const auto fields = wiring.outputFormatControlBounds();
                    const std::array<juce::Component*, 3> selectors{&view.rate, &view.sampleFormat, &view.period};
                    for (size_t i = 0; i < selectors.size(); ++i)
                        clear &= selectors[i]->isVisible() && selectors[i]->getBounds() == view.getLocalArea(&wiring, fields[i])
                            && fields[i].getBottom() < wiring.choosePreset.getY();
                    preparedAtEverySize &= wiring.listen.isVisible() && wiring.listen.isEnabled() && view.preparedSystemWiringCurrent()
                        && juce::JSON::toString(view.configuration()) == beforeResize && !view.ownsRoute() && !view.takeoverRequested;
                    if (height == 590) clear &= view.screenshot(evidence.getChildFile("prepared-compact-wiring.png")).isEmpty();
                }
                check("expanded wiring keeps the three format selectors, displays and listen button separate at short window heights", clear);
                check("resizing expanded wiring preserves the real prepared device and still requires a listen click", preparedAtEverySize);
                view.setSize(original.getWidth(), original.getHeight());
                wiring.setFormatsExpanded(originallyExpanded);
            }
            nativePreparation = juce::var(observation);
        }
    }
    {
        // A real private-desktop peer exercises the same ComboBox popup entry,
        // without injecting physical input or changing any system audio role.
        const auto dispatch = []
        {
            MSG message{}; const auto until=GetTickCount64()+40;
            while(GetTickCount64()<until)
                if(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
                { if(message.message!=WM_QUIT){TranslateMessage(&message);DispatchMessageW(&message);} }
                else Sleep(1);
        };
        const auto dismiss = [&] { const bool active=juce::PopupMenu::dismissAllActiveMenus();dispatch();return active; };
        dismiss();
        auto mainOwner=std::make_unique<SystemControlView>(false);auto& main=*mainOwner;main.stopTimer();
        main.stateRoot=evidence.getChildFile("main-input/AppState/Routes");
        main.preferencesFile=evidence.getChildFile("main-input/AppState/settings.json");
        main.setSize(1040,720);main.selectSession(presetFile);
        for(size_t n=0;n<main.endpoints.size();++n)
            if(main.endpoints[n].flow==EndpointFlow::render && juce::String(main.endpoints[n].id.c_str())==outputBefore)
                main.output.setSelectedId(int(n+1),juce::dontSendNotification);
        main.mode.setSelectedId(1,juce::dontSendNotification);main.refreshOutput(true);
        main.rate.setSelectedId(48000,juce::dontSendNotification);main.refreshOutput(false,true);
        main.reserve.setSelectedId(16,juce::dontSendNotification);main.prefill.setSelectedId(8192,juce::dontSendNotification);
        main.addToDesktop(0);main.setVisible(true);main.updateControls();
        main.source.grabKeyboardFocus();dispatch();
        const auto finishMainScan = [&] { return finishScan(main); };
        const auto origin=SystemControlView::InstalledIngressOrigin::mainInput;
        std::function<bool(const juce::PopupMenu&,int)> hasItem;
        hasItem=[&](const juce::PopupMenu& menu,int id)
        {
            for(juce::PopupMenu::MenuItemIterator it(menu);it.next();)
                if(it.getItem().itemID==id || (it.getItem().subMenu && hasItem(*it.getItem().subMenu,id)))return true;
            return false;
        };
        const auto settingsBefore=main.preferencesFile.loadFileAsString();
        const auto initial=juce::JSON::toString(main.preferences());
        const auto mainQueries=std::make_shared<std::atomic<int>>(0);
        auto* inputAccessibility=main.source.getAccessibilityHandler();
        auto* inputValue=inputAccessibility ? inputAccessibility->getValueInterface() : nullptr;
        check("INPUT accessibility retains its ComboBox identity description help and readonly selected text",
            inputAccessibility && inputAccessibility->getRole()==juce::AccessibilityRole::comboBox
            && inputAccessibility->getTitle()==main.source.getTitle()
            && inputAccessibility->getDescription()==main.source.getDescription()
            && inputAccessibility->getHelp()==main.source.getTooltip()
            && inputValue && inputValue->isReadOnly() && inputValue->getCurrentValueAsString()==main.source.displayText());
        if(inputValue)inputValue->setValueAsString("not an endpoint selection");
        check("INPUT accessibility starts collapsed and cannot write a device through its text value",
            inputAccessibility && inputAccessibility->getCurrentState().isExpandable()
            && inputAccessibility->getCurrentState().isCollapsed() && !inputAccessibility->getCurrentState().isExpanded()
            && juce::JSON::toString(main.preferences())==initial);
        check("main INPUT keeps the existing visible selector and no wiring page",main.mainInputPopupReady()
            && main.source.isVisible() && main.source.isEnabled() && !main.systemWiring
            && main.inspection==SystemControlView::Inspection::none && main.getPeer());
        bool measuredMenus=true;
        for(int sample=0;sample<2;++sample)
        {
            main.installedIngressQuery=queryInstalledIngresses;
            const auto started=juce::Time::getMillisecondCounterHiRes();
            if (sample == 0)
            {
                main.source.keyPressed(juce::KeyPress(juce::KeyPress::downKey));
                main.source.keyPressed(juce::KeyPress(juce::KeyPress::downKey));
            }
            else main.source.showPopup();
            const auto elapsed=juce::Time::getMillisecondCounterHiRes()-started;
            inputOpenTimings.add(elapsed);
            measuredMenus &= finishMainScan() && main.installedIngressPopup && main.installedIngressPopup->isVisible()
                && main.installedIngressPopup->isCurrentlyModal(false);
            inputMenuReadyTimings.add(juce::Time::getMillisecondCounterHiRes()-started);
            dismiss();
        }
        check("bounded real discovery timings use actual main menus without applying or persisting a choice",measuredMenus
            && inputOpenTimings.size()==2 && inputMenuReadyTimings.size()==2
            && juce::JSON::toString(main.preferences())==initial && main.preferencesFile.loadFileAsString()==settingsBefore
            && !main.ownsRoute() && !main.ownsAuthoring() && !main.takeoverRequested);
        if(fx!=actual.entries.end())
        {
            const auto entry=*fx;
            auto own=entry;
            own.kind=InstalledIngressKind::yourRack;
            own.endpoint.name=L"Virtual Render";
            const auto ownMenu=main.installedIngressMenu({own});
            bool ownLabel=false;
            for(juce::PopupMenu::MenuItemIterator row(ownMenu,true);row.next();)
                if(row.getItem().itemID==1)
                    ownLabel=row.getItem().text.startsWith("YourRack")
                        &&row.getItem().text.endsWith(juce::String::fromUTF8("共享回采"));
            check("a recognized own render endpoint offers only shared loopback without changing the route",
                ownLabel&&!hasItem(ownMenu,2)&&juce::JSON::toString(main.preferences())==initial&&!main.ownsRoute());
            main.installedIngressQuery=[mainQueries,entry]{++*mainQueries;InstalledIngresses found;found.entries.push_back(entry);return found;};
            const bool pressed=inputAccessibility && inputAccessibility->getActions().invoke(juce::AccessibilityActionType::press);
            check("INPUT accessibility press opens the custom modal and reports expanded even while the base flag is false",
                pressed && finishMainScan() && main.installedIngressPopup && main.installedIngressPopup->isVisible() && main.installedIngressPopup->isCurrentlyModal(false)
                && !main.source.isPopupActive() && inputAccessibility->getCurrentState().isExpanded()
                && !inputAccessibility->getCurrentState().isCollapsed());
            const bool menu=dismiss();
            check("INPUT accessibility returns to collapsed after actual custom-menu cancellation",
                inputAccessibility && inputAccessibility->getCurrentState().isCollapsed());
            check("opening the actual main INPUT with one FxSound waits for choice rather than selecting automatically",menu
                && *mainQueries==1 && juce::JSON::toString(main.preferences())==initial && !main.systemWiring
                && main.preferencesFile.loadFileAsString()==settingsBefore && !main.bufferPreparing);
            main.installedIngressSelection({entry},origin)(0);
            check("cancelled main input leaves output preset master and settings untouched",juce::JSON::toString(main.preferences())==initial
                && main.session==presetFile && presetFile.loadFileAsString()==presetBytes
                && main.stoppedMasterGain()==std::optional<double>(-23.0) && main.stoppedMasterMute()==std::optional<bool>(true)
                && main.preferencesFile.loadFileAsString()==settingsBefore);
            main.source.showPopup();
            finishMainScan();
            main.recordEndpointChanges(EndpointNotifications::propertiesChanged, GetTickCount64());
            main.installedIngressSelection({entry},origin)(1);dispatch();
            check("INPUT accessibility collapses after an explicit installed choice retires its actual menu",
                inputAccessibility && inputAccessibility->getCurrentState().isCollapsed() && !main.installedIngressPopup);
            check("explicit main FxSound choice uses the same actual render ingress without opening wiring or audio",
                main.configuration()["sourceId"].toString()==juce::String(entry.endpoint.id.c_str())
                && main.configuration()["sourceMode"].toString()=="loopback" && main.configuration()["outputId"].toString()==outputBefore
                && !main.systemWiring && !main.ownsRoute() && !main.ownsAuthoring() && !main.takeoverRequested);
        }
        if(cable!=actual.entries.end())
        {
            const auto pair=*cable;
            const auto menu=main.installedIngressMenu({pair});
            check("main cable menu offers both explicit reception modes and the manual device path",hasItem(menu,1)
                && hasItem(menu,2) && hasItem(menu,SystemControlView::manualInputChoice));
            bool captionUtf8=false;
            for(juce::PopupMenu::MenuItemIterator it(menu);it.next();)
                if(it.getItem().itemID==2)captionUtf8=it.getItem().text.startsWith(juce::String::fromUTF8("VB-CABLE · "))
                    && it.getItem().text.endsWith(juce::String::fromUTF8(" · 录音端接收"));
            check("main installed labels retain their actual UTF-8 family separator",captionUtf8);
            main.installedIngressQuery=[mainQueries,pair]{++*mainQueries;InstalledIngresses found;found.entries.push_back(pair);return found;};
            const auto beforePopup=juce::JSON::toString(main.preferences());
            const bool shown=inputAccessibility && inputAccessibility->getActions().invoke(juce::AccessibilityActionType::showMenu);
            check("INPUT accessibility showMenu reaches the same actual custom menu and readonly selected value",
                shown && finishMainScan() && inputAccessibility->getCurrentState().isExpanded() && inputValue
                && inputValue->getCurrentValueAsString()==main.source.displayText());
            bool menuPicture=false;
            if(auto* popup=juce::Component::getCurrentlyModalComponent())
            {
                const auto image=popup->createComponentSnapshot(popup->getLocalBounds(),true,1.5f);
                auto stream=evidence.getChildFile("main-input-popup.png").createOutputStream();
                menuPicture=stream && juce::PNGImageFormat().writeImageToStream(image,*stream);
            }
            const bool menuOpen=dismiss();
            check("main INPUT opens the real installed menu with unchanged choices and a rendered popup",menuOpen && menuPicture
                && juce::JSON::toString(main.preferences())==beforePopup && !main.systemWiring);
            main.exclusiveInput=true;main.inputSampleRate=48000;main.inputPeriodFrames=0;main.inputPcm24In32=false;
            main.installedIngressSelection({pair},origin)(2);
            const auto savedPair = juce::JSON::parse(main.preferencesFile);
            check("main recording choice applies the verified pair and preserves the existing reception request",
                main.configuration()["sourceId"].toString()==juce::String(pair.endpoint.id.c_str())
                && main.configuration()["sourceMode"].toString()=="capture" && main.wiringPlaybackTarget==juce::String(pair.playback.id.c_str())
                && main.exclusiveInput && main.inputSampleRate==48000 && !main.inputPcm24In32
                && main.configuration()["outputId"].toString()==outputBefore && !main.preparedSystemWiring
                && savedPair["sourceId"]==main.configuration()["sourceId"]
                && savedPair["wiringPlaybackTarget"].toString()==juce::String(pair.playback.id.c_str()));
            check("home input announces the selected Windows playback device and retains the receiver in its help",
                inputValue && inputValue->getCurrentValueAsString()==juce::String(pair.playback.name.c_str())
                && main.source.displayText()==inputValue->getCurrentValueAsString()
                && inputAccessibility->getHelp().contains(juce::String(pair.endpoint.name.c_str())));
            const auto recording=main.configuration();main.installedIngressSelection({pair},origin)(1);
            const auto loopback=main.configuration();bool keptOutput=true;
            for(const auto* key:{"outputId","outputMode","sampleRate","outputFormat","periodFrames","workerQuanta","prefillFrames","integerDither"})
                keptOutput &= recording[key]==loopback[key];
            check("main alternate loopback keeps its original semantics and all output settings",keptOutput
                && loopback["sourceId"].toString()==juce::String(pair.playback.id.c_str()) && loopback["sourceMode"].toString()=="loopback"
                && !main.exclusiveInput && main.inputSampleRate==0 && main.inputPeriodFrames==0 && !main.inputPcm24In32
                && main.wiringPlaybackTarget.isEmpty() && !main.systemWiring);
            const auto selectedOutput=main.output.getSelectedId();
            main.output.setSelectedId(0,juce::dontSendNotification);main.rememberedOutput.clear();
            const auto defaults=main.defaultOutputs;
            const bool defaultsPending=main.defaultRolesPending;
            const auto previousRoleQuery=main.defaultRoleQuery;
            main.defaultRolesPending=false;
            main.defaultOutputs[0]=main.defaultOutputs[1]={outputBefore.toWideCharPointer(),0,true};
            main.defaultRoleQuery=[&] { return main.defaultOutputs; };
            main.installedIngressSelection({pair},origin)(2);
            const bool showingWiring=main.inspection==SystemControlView::Inspection::wiring && main.systemWiring
                && main.systemWiring->isShowing();
            check("main paired input opens wiring at the output choice without selecting it", showingWiring
                && main.configuration()["outputId"].toString().isEmpty()
                && main.wiringPlaybackTarget==juce::String(pair.playback.id.c_str()) && !main.preparedSystemWiring
                && main.systemWiring->useCurrentOutput.isEnabled()
                && main.systemWiring->nextControlCueBounds()==main.systemWiring->useCurrentOutput.getBounds().expanded(3)
                && !main.systemWiring->prepare.isEnabled()
                && main.screenshot(evidence.getChildFile("main-input-next-output.png")).isEmpty());
            const auto remoteOutput = std::find_if(main.endpoints.begin(), main.endpoints.end(), [](const auto& endpoint)
            { return endpoint.flow == EndpointFlow::render && juce::String(endpoint.name.c_str()).containsIgnoreCase("ToDesk Virtual Audio"); });
            if (showingWiring && remoteOutput != main.endpoints.end()
                && juce::isPositiveAndBelow(selectedOutput - 1, int(main.endpoints.size())))
            {
                auto& wiring = *main.systemWiring;
                const auto hardwareDefaults = main.defaultOutputs;
                main.defaultOutputs[0] = main.defaultOutputs[1] = {remoteOutput->id, 0, true};
                main.updateControls();
                const auto hardwareName = juce::String(main.endpoints[size_t(selectedOutput - 1)].name.c_str());
                int hardwarePosition = -1, remotePosition = -1;
                for (int i = 0; i < wiring.physical.getNumItems(); ++i)
                {
                    const auto text = wiring.physical.getItemText(i);
                    if (text == juce::String(remoteOutput->name.c_str())) remotePosition = i;
                    if (text == hardwareName) hardwarePosition = i;
                }
                check("actual ToDesk default stays manually selectable below hardware and receives no shortcut",
                    !remoteOutput->hardwareBacked && !wiring.useCurrentOutput.isVisible() && !main.output.getSelectedId()
                    && wiring.nextControlCueBounds() == wiring.physical.getBounds().expanded(3)
                    && hardwarePosition >= 0 && remotePosition > hardwarePosition
                    && wiring.physical.isItemEnabled(wiring.physical.getItemId(remotePosition)));
                main.defaultOutputs = hardwareDefaults;
                main.updateControls();
            }
            if (showingWiring && fx!=actual.entries.end())
            {
                auto& wiring=*main.systemWiring;
                auto changedDefaults = main.defaultOutputs;
                changedDefaults[0]=changedDefaults[1]={fx->endpoint.id,0,true};
                main.defaultRoleQuery=[changedDefaults] { return changedDefaults; };
                wiring.useCurrentOutput.onClick();
                int manualFx=0;
                for (int i=0; i<wiring.physical.getNumItems(); ++i)
                    if (wiring.physical.getItemText(i)==juce::String(fx->endpoint.name.c_str()))
                        manualFx=wiring.physical.getItemId(i);
                check("a fresh default change invalidates the old shortcut and leaves manual output available",
                    !wiring.useCurrentOutput.isVisible() && !wiring.useCurrentOutput.isEnabled()
                    && wiring.nextControlCueBounds()==wiring.physical.getBounds().expanded(3)
                    && manualFx>0 && wiring.physical.isItemEnabled(manualFx) && !main.output.getSelectedId()
                    && main.notice == juce::String::fromUTF8("听音设备已变化或未能确认，请重新选择。")
                    && !main.preparedSystemWiring && !main.takeoverRequested);
                main.defaultOutputs[0]=main.defaultOutputs[1]={outputBefore.toWideCharPointer(),0,true};
                main.defaultRoleQuery=[&] { return main.defaultOutputs; };
                main.updateControls();
            }
            if (showingWiring) main.systemWiring->useCurrentOutput.onClick();
            const bool checkingOutput = showingWiring && main.requestedOutputRateScan && !main.systemWiring->prepare.isEnabled()
                && main.systemWiring->prepare.getButtonText().contains(juce::String::fromUTF8("正在查询输出格式"));
            // Recreate the property notification a driver can emit just as
            // the user confirms the output. The fixture stops the normal timer,
            // so it must also service the catalog which gates both format jobs.
            main.recordEndpointChanges(EndpointNotifications::propertiesChanged, GetTickCount64());
            const auto formatDeadline = GetTickCount64()+6000;
            while ((main.deviceQueriesPending() || main.endpointChangesPending) && GetTickCount64()<formatDeadline)
            {
                main.pollEndpointChanges(GetTickCount64());
                main.pollInputFormatScan(); main.pollOutputRateScan();
                Sleep(1);
            }
            check("a metadata refresh during output confirmation drains the catalog and format work",
                !main.endpointChangesPending && !main.deviceQueriesPending() && !main.ownsRoute() && !main.takeoverRequested);
            check("explicit output confirmation stays on wiring and keeps preparation separate", showingWiring
                && checkingOutput && !main.deviceQueriesPending() && main.systemWiring->physical.hasKeyboardFocus(false)
                && main.inspection==SystemControlView::Inspection::wiring && main.output.getSelectedId()==selectedOutput
                && main.configuration()["outputId"].toString()==outputBefore && !main.preparedSystemWiring
                && main.systemWiring->prepare.isEnabled() && !main.ownsRoute() && !main.takeoverRequested);
            main.hideInspection();
            main.defaultRoleQuery=previousRoleQuery;
            main.defaultOutputs=defaults; main.defaultRolesPending=defaultsPending;
            main.output.setSelectedId(selectedOutput,juce::dontSendNotification);main.updateControls();
            auto staleOutput=main.installedIngressSelection({pair},origin);
            main.output.setSelectedId(0,juce::dontSendNotification);const auto changedOutput=juce::JSON::toString(main.preferences());staleOutput(1);
            check("main old menu cannot overwrite a later output selection",juce::JSON::toString(main.preferences())==changedOutput);
            main.output.setSelectedId(selectedOutput,juce::dontSendNotification);
            auto staleMode=main.installedIngressSelection({pair},origin);main.mode.setSelectedId(2,juce::dontSendNotification);
            const auto changedMode=juce::JSON::toString(main.preferences());staleMode(1);
            check("main old menu cannot apply after a later mode request",juce::JSON::toString(main.preferences())==changedMode);
            main.mode.setSelectedId(1,juce::dontSendNotification);main.updateControls();
            main.source.showPopup();
            finishMainScan();
            const bool expandedBeforePage=inputAccessibility && inputAccessibility->getCurrentState().isExpanded();
            main.showSoundSettings(true);dispatch();
            check("INPUT accessibility collapses when Settings retires the custom menu",expandedBeforePage
                && inputAccessibility->getCurrentState().isCollapsed() && !main.installedIngressPopup);
            main.showSoundSettings(false);
            auto stalePage=main.installedIngressSelection({pair},origin);main.showSoundSettings(true);
            const auto settings=juce::JSON::toString(main.preferences());stalePage(1);
            check("main delayed choice is rejected when Settings owns the page",juce::JSON::toString(main.preferences())==settings);
            main.showSoundSettings(false);
            auto oldMenu=main.installedIngressSelection({pair},origin);main.source.showPopup();finishMainScan();
            const auto newerMenu=juce::JSON::toString(main.preferences());oldMenu(1);
            check("a newer actual main popup revokes its predecessor callback",juce::JSON::toString(main.preferences())==newerMenu);dismiss();
            main.source.showPopup();finishMainScan();const bool activeBeforeBusy=juce::Component::getCurrentlyModalComponent()!=nullptr;
            const auto beforeBusyClose=juce::JSON::toString(main.preferences());
            main.bufferPreparing=true;main.updateControls();dispatch();
            check("INPUT accessibility collapses when preparation disables and retires its menu",
                inputAccessibility && inputAccessibility->getCurrentState().isCollapsed() && !main.installedIngressPopup);
            const bool busyRetired=!juce::PopupMenu::dismissAllActiveMenus();dispatch();main.bufferPreparing=false;main.updateControls();
            check("an already open main popup retires when preparation disables its input",activeBeforeBusy && busyRetired
                && juce::JSON::toString(main.preferences())==beforeBusyClose);
            auto busy=main.installedIngressSelection({pair},origin);main.bufferPreparing=true;
            const auto heldBusy=juce::JSON::toString(main.preferences());const auto queriesBefore=mainQueries->load();
            const bool busyPopup=main.showMainInputPopup();busy(1);main.bufferPreparing=false;
            check("main busy guard declines discovery and a delayed choice",!busyPopup && *mainQueries==queriesBefore
                && juce::JSON::toString(main.preferences())==heldBusy);
            auto asio=main.installedIngressSelection({pair},origin);main.mode.setSelectedId(4,juce::dontSendNotification);
            const auto asioSettings=juce::JSON::toString(main.preferences());const bool asioPopup=main.showMainInputPopup();asio(1);
            check("ASIO retains its original input path without invoking the main WASAPI picker",!asioPopup
                && *mainQueries==queriesBefore && juce::JSON::toString(main.preferences())==asioSettings);
            main.mode.setSelectedId(1,juce::dontSendNotification);main.updateControls();
            auto recovery=main.installedIngressSelection({pair},origin);main.pendingDefaultRecovery.message="retained recovery";
            const auto recoverySettings=juce::JSON::toString(main.preferences());const bool recoveryPopup=main.showMainInputPopup();recovery(1);
            check("held recovery cannot be bypassed by main discovery or an old selection",!recoveryPopup
                && *mainQueries==queriesBefore && juce::JSON::toString(main.preferences())==recoverySettings);
            main.pendingDefaultRecovery={};main.updateControls();
        }
        const auto manualMenu=main.installedIngressMenu({},true);
        check("empty installed list still exposes a manual input action",hasItem(manualMenu,SystemControlView::manualInputChoice));
        main.installedIngressQuery=[mainQueries]{++*mainQueries;return InstalledIngresses{};};
        const auto beforeEmpty=juce::JSON::toString(main.preferences());
        main.source.showPopup();finishMainScan();
        auto* emptyPopup=juce::Component::getCurrentlyModalComponent();
        const bool offersHelp=hasHelp(emptyPopup);
        if (offersHelp) emptyPopup->exitModalState(SystemControlView::installedIngressHelpChoice);
        dispatch();
        check("empty main discovery opens the entry guide without choosing an endpoint or starting a route",
            offersHelp && main.inspection==SystemControlView::Inspection::source && main.sourceSetup
            && juce::JSON::toString(main.preferences())==beforeEmpty && !main.ownsRoute() && !main.takeoverRequested
            && main.screenshot(evidence.getChildFile("empty-discovery-guide.png")).isEmpty());
        main.hideInspection();main.source.grabKeyboardFocus();dispatch();
        main.installedIngressQuery=[mainQueries]{++*mainQueries;InstalledIngresses found;found.unavailable=1;return found;};
        main.source.showPopup();finishMainScan();const bool partialManual=main.source.isPopupActive() && !main.installedIngressPopup;
        check("partial discovery offers manual input instead of suggesting a new installation",
            partialManual && dismiss() && juce::JSON::toString(main.preferences())==beforeEmpty);
        main.installedIngressQuery=[mainQueries]() -> InstalledIngresses {++*mainQueries;throw std::runtime_error("main query failure");};
        main.source.showPopup();finishMainScan();const bool exceptionPopup=dismiss();
        check("actual query exception keeps the manual popup usable and releases busy state",exceptionPopup && !main.bufferPreparing
            && juce::JSON::toString(main.preferences())==beforeEmpty);
        const auto beforeManualQueries=mainQueries->load();
        main.installedIngressSelection({},origin)(SystemControlView::manualInputChoice);
        // The production callback defers the raw popup until the previous
        // menu has retired. Stop pumping as soon as this new menu exists.
        const auto manualUntil=GetTickCount64()+1000;
        while(!juce::Component::getCurrentlyModalComponent() && GetTickCount64()<manualUntil)
        {
            MSG message{};
            if(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
            { if(message.message!=WM_QUIT){TranslateMessage(&message);DispatchMessageW(&message);} }
            else Sleep(1);
        }
        check("INPUT accessibility reports the original raw manual popup as expanded",
            inputAccessibility && main.source.isPopupActive() && inputAccessibility->getCurrentState().isExpanded()
            && inputValue && inputValue->getCurrentValueAsString()==main.source.displayText());
        const bool rawPopup=dismiss();
        check("INPUT accessibility returns to collapsed after the raw menu closes",
            inputAccessibility && inputAccessibility->getCurrentState().isCollapsed() && !main.source.isPopupActive());
        check("manual action opens the original raw ComboBox without recursing into discovery",rawPopup
            && *mainQueries==beforeManualQueries && juce::JSON::toString(main.preferences())==beforeEmpty);
        const auto release=std::make_shared<std::atomic<bool>>(false);
        main.installedIngressQuery=[release,actual]
        {
            while(!release->load()) Sleep(1);
            return actual;
        };
        main.source.showPopup();
        const bool pending=main.installedIngressScan && !main.installedIngressPopup && !main.bufferPreparing
            && main.sourceActivity.getText().contains(juce::String::fromUTF8("正在查找"));
        main.source.showPopup();
        const bool manualWhileSearching=main.source.isPopupActive() && !main.installedIngressPopup;
        *release=true;
        check("a second click during a blocked scan opens manual devices and retires the pending result",
            finishMainScan() && pending && manualWhileSearching && main.source.isPopupActive()
            && !main.installedIngressPopup && juce::JSON::toString(main.preferences())==beforeEmpty);
        dismiss();
        check("all main choices keep the original muted first-listen file and custom buffering",main.session==presetFile
            && presetFile.loadFileAsString()==presetBytes && main.stoppedMasterGain()==std::optional<double>(-23.0)
            && main.stoppedMasterMute()==std::optional<bool>(true) && main.reserve.getSelectedId()==16 && main.prefill.getSelectedId()==8192
            && !main.route.snapshot().processId && !main.authoring.snapshot().processId && !main.defaultLease.active()
            && main.defaultLease.canClose() && !main.takeoverRequested);
        check("main input choice stays on the actual system panel",main.screenshot(evidence.getChildFile("main-input-system.png")).isEmpty());
        main.source.setSelectedId(0, juce::dontSendNotification);
        main.rememberedSource.clear();
        main.wiringPlaybackTarget.clear();
        main.showSystemWiring();
        dispatch();
        const auto* wiring = main.systemWiring.get();
        const auto beforeHelp = juce::JSON::toString(main.preferences());
        main.installedIngressQuery = [] { return InstalledIngresses{}; };
        main.systemWiring->input.showPopup();
        const bool lookupFinished = finishMainScan();
        dispatch();
        const bool helpMenuOffered = main.installedIngressPopup && wiring && wiring->input.customPopupVisible()
            && main.inspection == SystemControlView::Inspection::wiring;
        if (helpMenuOffered) main.installedIngressPopup->exitModalState(SystemControlView::installedIngressHelpChoice);
        dispatch();
        const auto isGuide = [&]
        {
            return main.inspection == SystemControlView::Inspection::source && main.sourceSetup && main.sourceSetup->guideVisible();
        };
        int visibleVendorActions = 0;
        if (isGuide())
        {
            const auto visible = main.sourceSetup->guideViewport.getViewArea();
            for (auto* child : main.sourceSetup->guide().getChildren())
                if (const auto* button = dynamic_cast<juce::TextButton*>(child); button && button->isShowing()
                    && (button->getButtonText() == "VB-CABLE" || button->getButtonText() == juce::String::fromUTF8("FxSound 官网"))
                    && visible.contains(button->getBounds()) && button->getBottom() <= visible.getY() + visible.getHeight() / 3)
                    ++visibleVendorActions;
        }
        const bool guided = lookupFinished && helpMenuOffered && isGuide() && visibleVendorActions == 2
            && !juce::Component::getCurrentlyModalComponent()
            && !main.monitorGain.isVisible() && !main.saveButton.isVisible()
            && main.inspectionReturn.getButtonText() == juce::String::fromUTF8("返回系统接线");
        check("choosing help from an empty INPUT menu opens the vendor links with a direct Back action",
            guided && juce::JSON::toString(main.preferences()) == beforeHelp && !main.ownsRoute() && !main.takeoverRequested
            && main.screenshot(evidence.getChildFile("first-wiring-entry-help.png")).isEmpty());
        main.inspectionReturn.onClick();
        check("Back preserves the exact first wiring panel and current choices after help",
            guided && main.inspection == SystemControlView::Inspection::wiring && main.systemWiring.get() == wiring
            && main.systemWiring->input.isShowing() && juce::JSON::toString(main.preferences()) == beforeHelp && !main.ownsRoute());
        main.openInstalledIngressHelp(SystemControlView::InstalledIngressOrigin::wiring);
        auto* manual = isGuide() ? dynamic_cast<juce::TextButton*>(main.sourceSetup->guide().findChildWithID("guideChooseManualInput")) : nullptr;
        const auto previousEffectsPending = main.outputEffectsPending;
        main.outputEffectsPending = true;
        main.updateControls();
        check("the manual chooser advertises a pending device check instead of accepting a dead click",
            manual && manual->isShowing() && !manual->isEnabled()
            && manual->getButtonText().contains(juce::String::fromUTF8("查询"))
            && juce::JSON::toString(main.preferences()) == beforeHelp);
        main.outputEffectsPending = previousEffectsPending;
        main.updateControls();
        const bool manualVisible = manual && manual->isShowing() && manual->isEnabled()
            && main.sourceSetup->guideViewport.getViewArea().contains(main.sourceSetup->guide().getLocalBounds())
            && !main.sourceSetup->steps.isVisible() && !main.sourceSetup->scopeJump.isVisible()
            && !main.sourceSetup->details.isVisible() && !main.sourceSetup->pairing.isVisible();
        if (manualVisible) manual->onClick();
        dispatch();
        check("manual input opens the original chooser in one step without changing wiring or starting playback",
            manualVisible && main.inspection == SystemControlView::Inspection::wiring && main.systemWiring.get() == wiring
            && main.systemWiring->input.isPopupActive() && !main.installedIngressPopup
            && juce::JSON::toString(main.preferences()) == beforeHelp && !main.ownsRoute() && !main.takeoverRequested);
        dismiss();
        main.installedIngressQuery = [] { InstalledIngresses found; found.unavailable = 1; return found; };
        main.systemWiring->input.showPopup();
        const bool manualOffered = finishMainScan() && main.installedIngressPopup && main.systemWiring->input.customPopupVisible();
        const auto directList = main.installedIngressMenu({}, false, main.endpoints);
        bool directDevice = false;
        for (juce::PopupMenu::MenuItemIterator row(directList); row.next();)
            directDevice |= row.getItem().itemID >= SystemControlView::firstManualIngressDevice && row.getItem().isEnabled;
        if (manualOffered) main.installedIngressPopup->exitModalState(0);
        dispatch();
        check("an incomplete scan offers manual devices directly and cancellation leaves the route untouched",
            manualOffered && directDevice && !hasItem(directList, SystemControlView::manualInputChoice)
            && main.inspection == SystemControlView::Inspection::wiring && !main.systemWiring->input.isPopupActive()
            && !main.installedIngressPopup && juce::JSON::toString(main.preferences()) == beforeHelp
            && !main.ownsRoute() && !main.takeoverRequested);
        main.installedIngressSelection({},SystemControlView::InstalledIngressOrigin::wiring)(SystemControlView::manualInputChoice);
        dispatch();
        check("a chooser without an inline catalog can still hand off to the original device list",
            main.inspection == SystemControlView::Inspection::wiring && main.systemWiring->input.isPopupActive()
            && !main.installedIngressPopup && juce::JSON::toString(main.preferences()) == beforeHelp);
        dismiss();
        main.hideInspection();
        auto beforeInstallCatalog = main.endpoints;
        std::erase_if(beforeInstallCatalog, [&](const auto& endpoint)
        {
            return std::any_of(actual.entries.begin(), actual.entries.end(), [&](const auto& entry)
            { return endpoint.id == entry.endpoint.id || endpoint.id == entry.playback.id; });
        });
        const bool fixturesRemoved = beforeInstallCatalog.size() < main.endpoints.size();
        main.adoptEndpointCatalog(std::move(beforeInstallCatalog), 0, true);
        main.installedIngressQuery = [] { return InstalledIngresses{}; };
        main.source.grabKeyboardFocus();
        main.source.showPopup();
        const bool emptyScan = finishMainScan() && hasHelp(main.installedIngressPopup.getComponent());
        if (emptyScan) main.installedIngressPopup->exitModalState(SystemControlView::installedIngressHelpChoice);
        dispatch();
        const auto beforeRecheck = juce::JSON::toString(main.preferences());
        const auto savedBeforeRecheck = main.preferencesFile.loadFileAsString();
        const auto outputBeforeRecheck = main.configuration()["outputId"].toString();
        const auto defaultsBeforeRecheck = queryDefaultRenderEndpoints();
        auto reread = std::make_shared<InstalledIngresses>();
        main.installedIngressQuery = [reread] { *reread = queryInstalledIngresses(); return *reread; };
        auto* guide = isGuide() ? &main.sourceSetup->guide() : nullptr;
        auto* recheck = guide ? dynamic_cast<juce::TextButton*>(guide->findChildWithID("guideFindNewInput")) : nullptr;
        auto* legacyRefresh = guide ? guide->findChildWithID("guideRefresh") : nullptr;
        const bool actionable = recheck && recheck->isShowing() && recheck->isEnabled()
            && legacyRefresh && !legacyRefresh->isVisible()
            && main.sourceSetup->guideViewport.getViewArea().contains(recheck->getBounds());
        if (actionable) recheck->onClick();
        const bool refreshing = main.deviceCatalogScan && main.inspection == SystemControlView::Inspection::wiring;
        const auto deadline = GetTickCount64() + 5000;
        while (main.deviceCatalogScan && GetTickCount64() < deadline) { main.pollDeviceCatalog(GetTickCount64()); Sleep(1); }
        const bool recheckFinished = finishMainScan();
        auto* newMenu = main.installedIngressPopup.getComponent();
        check("single setup action refreshes the real catalog and offers installed inputs without writing preferences",
            fixturesRemoved && emptyScan && actionable && refreshing && !main.deviceCatalogScan && recheckFinished && newMenu
            && !main.confirmedIngressPairs.empty() && !main.source.getSelectedId() && !main.ownsRoute()
            && main.preferencesFile.loadFileAsString() == savedBeforeRecheck
            && juce::JSON::toString(main.preferences()) == beforeRecheck);
        if (newMenu && recheckFinished)
        {
            main.recordInstalledIngresses(*reread);
            const auto pair = std::find_if(reread->entries.begin(), reread->entries.end(), [](const auto& entry)
            { return entry.kind == InstalledIngressKind::vbCable; });
            if (pair != reread->entries.end()) newMenu->exitModalState(int(pair - reread->entries.begin()) * 2 + 2);
            dispatch();
            const auto defaultsAfter = queryDefaultRenderEndpoints();
            check("selecting a newly discovered real cable binds both ends and leaves playback stopped",
                pair != reread->entries.end() && main.configuration()["sourceId"].toString() == juce::String(pair->endpoint.id.c_str())
                && main.wiringPlaybackTarget == juce::String(pair->playback.id.c_str())
                && main.configuration()["outputId"].toString() == outputBeforeRecheck
                && std::equal(defaultsBeforeRecheck.begin(), defaultsBeforeRecheck.end(), defaultsAfter.begin(), [](const auto& a, const auto& b)
                    { return a.id == b.id && a.error == b.error && a.available == b.available; })
                && main.session == presetFile && !main.ownsRoute() && !main.defaultLease.active());
        }
        dismiss();
        const auto savedInput = main.configuration()["sourceId"].toString();
        const auto savedPlayback = main.wiringPlaybackTarget;
        const auto waitForCatalog = [&]
        {
            const auto limit = GetTickCount64() + 5000;
            while (main.deviceCatalogScan && GetTickCount64() < limit) { main.pollDeviceCatalog(GetTickCount64()); Sleep(1); }
            return !main.deviceCatalogScan;
        };
        const bool reopen = main.showWiringFromInputSetup();
        const bool knownInputRefresh = main.deviceCatalogScan && main.wiringIngressRefresh;
        check("input setup handoff refreshes a configured route without reopening its input picker",
            reopen && knownInputRefresh && waitForCatalog() && savedInput.isNotEmpty()
            && main.configuration()["sourceId"].toString() == savedInput && main.wiringPlaybackTarget == savedPlayback
            && !main.installedIngressPopup && !main.ownsRoute());

        main.source.setSelectedId(0, juce::dontSendNotification);
        main.rememberedSource.clear(); main.wiringPlaybackTarget.clear();
        main.hideInspection();
        const auto beforeHandoff = main.preferencesFile.loadFileAsString();
        const bool handoff = main.showWiringFromInputSetup();
        const bool waitingForFreshChoices = main.deviceCatalogScan && main.wiringIngressRefresh && !main.installedIngressPopup;
        const bool choicesReady = waitForCatalog() && finishMainScan();
        check("first input setup handoff opens fresh choices without selecting input or changing desktop preferences",
            handoff && waitingForFreshChoices && choicesReady && main.installedIngressPopup
            && !main.source.getSelectedId() && main.rememberedSource.empty()
            && main.preferencesFile.loadFileAsString() == beforeHandoff && !main.ownsRoute() && !main.defaultLease.active());
        dismiss();

        for (const bool missingReceiver : {true, false})
        {
            const auto missing = juce::String(missingReceiver ? "{0.0.1.00000000}" : "{0.0.0.00000000}")
                + ".{872f5189-654e-4a63-a7df-fdeed6c51467}";
            main.source.setSelectedId(0, juce::dontSendNotification);
            main.rememberedSource = (missingReceiver ? missing : savedInput).toWideCharPointer();
            main.rememberedSourceFlow = EndpointFlow::capture;
            main.wiringPlaybackTarget = missingReceiver ? savedPlayback : missing;
            const auto savedBefore = main.preferencesFile.loadFileAsString();
            const bool opened = main.showWiringFromInputSetup();
            const bool catalogReady = opened && waitForCatalog();
            const bool repairedHandoff = catalogReady && finishMainScan();
            const auto afterRecovery = main.preferences();
            const bool inputPreserved = afterRecovery["sourceId"].toString() == (missingReceiver ? missing : savedInput)
                && afterRecovery["wiringPlaybackTarget"].toString() == (missingReceiver ? savedPlayback : missing);
            const bool preferencesPreserved = main.preferencesFile.loadFileAsString() == savedBefore;
            check(missingReceiver ? "input setup offers real replacements for an offline remembered receiver"
                                  : "input setup offers real replacements for an offline paired playback endpoint",
                repairedHandoff && main.installedIngressPopup && !main.confirmedIngressPairs.empty());
            check(missingReceiver ? "offline receiver choices preserve current settings and playback ownership"
                                  : "offline playback endpoint choices preserve current settings and playback ownership",
                inputPreserved && preferencesPreserved && !main.ownsRoute() && !main.defaultLease.active());
            dismiss();
        }
        main.removeFromDesktop();
    }
    auto* report = new juce::DynamicObject;
    report->setProperty("count", count); report->setProperty("failed", failed); report->setProperty("cases", cases);
    report->setProperty("configuration", view.configuration()); report->setProperty("notice", view.notice);
    report->setProperty("discovered",discovered);
    report->setProperty("discoveryTimings",juce::var(discoveryTimings));
    report->setProperty("inputOpenWallMs",juce::var(inputOpenTimings));
    report->setProperty("inputMenuReadyWallMs",juce::var(inputMenuReadyTimings));
    report->setProperty("nativePreparation", nativePreparation);
    report->setProperty("timingScope", "Private native peer: handler return and menu-ready wall time are measured separately for two actual scans. The fixture checks completion at 1 ms intervals. No cold-cache, physical-input or displayed-frame latency claim.");
    report->setProperty("scope", "Actual local identity query and production button handler with isolated app settings; simulated empty/busy guards. No OS mouse gesture, audio, signature or install qualification.");
    report->setProperty("screenshotSaved", screenshotSaved);
    report->setProperty("screenshotBeforeSimulatedFailures", true);
    return juce::var(report);
}
}
