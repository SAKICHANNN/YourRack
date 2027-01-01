#include "ui/SystemControlView.h"
#include "audio/ProcessGraph.h"

namespace aura {
juce::var SystemControlView::settingsUsabilityChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases; int failures=0;
    const auto check=[&](const char* name, bool ok) {
        auto* row=new juce::DynamicObject; row->setProperty("name",name); row->setProperty("passed",ok);
        cases.add(juce::var(row)); failures+=!ok;
    };
    {
        // Exercise the menu model without opening any audio endpoint.
        auto panel = std::make_unique<SystemWiringPanel>();
        panel->setSize(756, 292);
        std::vector<AudioEndpoint> devices {
            {L"capture", L"Cable RX", EndpointFlow::capture},
            {L"dac", L"Monitors", EndpointFlow::render, true},
            {L"spare", L"Headphones", EndpointFlow::render, true}
        };
        const auto project = [&](const juce::String& playback = {}, const juce::String& current = {})
        {
            panel->update(devices, 1, 2, 1, playback, {}, true, false, {}, {}, {}, false, true, current);
        };
        project();
        const auto id = panel->input.getItemId(2);
        panel->physical.setSelectedId(id, juce::dontSendNotification);
        project();  // The owner hasn't received the pending popup choice yet.
        check("an unchanged device poll cannot take a pending headphone choice back to the DAC",
              id > 0 && panel->physical.getSelectedId() == id);
        const auto offered = [&](bool enabled, const juce::String& name)
        {
            for (juce::PopupMenu::MenuItemIterator it(*panel->physical.getRootMenu(), true); it.next();)
                if (it.getItem().itemID == id) return it.getItem().isEnabled == enabled && it.getItem().text.startsWith(name);
            return false;
        };
        project("spare");
        const bool paired = offered(false, "Headphones");
        devices.back().name = L"Studio headphones";
        project();
        const bool renamed = offered(true, "Studio headphones");
        std::swap(devices[1], devices[2]);
        project({}, "spare");
        check("changed playback conflicts, renamed devices and reordered defaults refresh the same endpoint identity",
              paired && renamed && panel->physical.getSelectedId() == id && panel->physical.getItemId(0) == id);
        devices[1].flow = EndpointFlow::capture;
        project({}, "spare");
        check("a render device replaced by a capture device is immediately removed from listening outputs",
              panel->input.getItemId(1) != id && panel->physical.indexOfItemId(id) < 0);
    }
    auto storage=std::make_unique<SystemControlView>(false); auto& v=*storage; v.stopTimer();
    v.preferencesFile=evidence.getChildFile("not-written-settings.json"); v.stateRoot=evidence.getChildFile("not-started-routes");
    auto graph=std::make_unique<ProcessGraph>(); v.session=evidence.getChildFile("stopped-fixture.aura");
    check("fixture saves without starting audio",v.session.replaceWithText(juce::JSON::toString(graph->session())));
    v.endpoints={{L"ui-input",L"Windows input",EndpointFlow::capture},{L"ui-output",L"Listening DAC"}};
    v.source.clear(juce::dontSendNotification); v.source.addItem("Windows input",1); v.source.setSelectedId(1,juce::dontSendNotification);
    v.output.clear(juce::dontSendNotification); v.output.addItem("Listening DAC",2); v.output.setSelectedId(2,juce::dontSendNotification);
    v.rate.addItem("48000",48000); v.rate.setSelectedId(48000,juce::dontSendNotification);
    v.period.addItem("256",256); v.period.setSelectedId(256,juce::dontSendNotification);
    v.inputOptions.supported=true; v.inputOptions.sampleRate=48000; v.inputOptions.channels=2;
    v.options.supported=true; v.options.sampleRate=48000; v.options.periods={256};
    int queries=0,probes=0,starts=0;
    v.asioProbeQuery=[&](const std::wstring&,AsioOutputInfo&,std::string&){++probes;return false;};
    v.asioInputProbeQuery=v.asioProbeQuery;
    v.sharedInputQuery=[&](const std::wstring&,EndpointFlow,bool){++queries;return InputOptions{};};
    v.exclusiveInputQuery=[&](const std::wstring&,uint32_t,bool){++queries;return InputOptions{};};
    const auto liveQueries=std::make_shared<std::atomic<int>>(0);
    v.switchOutputProfile=[liveQueries](OutputRateScan&){++*liveQueries;};
    v.systemOutputReadyAction=[&]{++starts;};
    v.setSize(1040,720); v.showSoundSettings(true); v.updateControls();
    const auto prefs=juce::JSON::toString(v.preferences()), config=juce::JSON::toString(v.configuration());
    const auto fileBytes=v.session.loadFileAsString();
    struct VisibilityChanges final : juce::ComponentListener {
        int changes=0;
        void componentVisibilityChanged(juce::Component&) override { ++changes; }
    } stableVisibility;
    v.mode.addComponentListener(&stableVisibility); v.bufferDetails.addComponentListener(&stableVisibility);
    v.updateControls(); v.updateControls();
    check("idle polling never hides and reshow focused device controls",stableVisibility.changes==0);
    v.mode.removeComponentListener(&stableVisibility); v.bufferDetails.removeComponentListener(&stableVisibility);
    const auto isolated=[&]{return !queries&&!probes&&!starts&&liveQueries->load()==0&&!v.preferencesFile.exists()
        &&prefs==juce::JSON::toString(v.preferences())&&config==juce::JSON::toString(v.configuration())
        &&fileBytes==v.session.loadFileAsString()&&!v.route.snapshot().processId&&!v.authoring.snapshot().processId;};
    const auto noOverlap=[&] {
        juce::Array<juce::Component*> visible;
        for(auto* c: v.getChildren()) if(c->isVisible()&&c->getWidth()&&c->getHeight()) visible.add(c);
        for(int i=0;i<visible.size();++i) for(int j=i+1;j<visible.size();++j)
            if(visible[i]->getBounds().intersects(visible[j]->getBounds())) return false;
        return true;
    };
    // The same keys must stay mounted while the window is dragged. Count
    // actual component callbacks, including moves of an invisible selector.
    const auto dragPage = [&](const char* title)
    {
        struct Trace final : juce::ComponentListener
        {
            int moves = 0, visibility = 0, hidden = 0;
            void componentMovedOrResized(juce::Component& c, bool, bool) override
            { ++moves; if (!c.isVisible()) ++hidden; }
            void componentVisibilityChanged(juce::Component&) override { ++visibility; }
        } trace;
        juce::Component* keys[] { &v.mode, &v.period, &v.rate, &v.sampleFormat, &v.oversampling,
            &v.dither, &v.highQualitySrc, &v.srcPlanReadout, &v.srcPlanHelp, &v.appearanceButton,
            &v.stayInTray, &v.globalMuteOption, &v.globalMuteChordChoice, &v.source, &v.output };
        int shownKeys = 0;
        for (auto* key : keys)
        {
            if (key->isVisible()) ++shownKeys;
            key->addComponentListener(&trace);
        }
        constexpr int frames = 40;
        const auto startTime = juce::Time::getMillisecondCounterHiRes();
        for (int frame = 1; frame <= frames; ++frame)
        {
            const int step = juce::jmin(frame, frames - frame);
            v.setSize(1040 + 12 * step, 720 + 7 * step);
        }
        const auto elapsed = juce::Time::getMillisecondCounterHiRes() - startTime;
        for (auto* key : keys) key->removeComponentListener(&trace);
        check(title, isolated() && noOverlap() && trace.visibility == 0 && trace.hidden == 0
            && trace.moves <= shownKeys * frames);
        auto* row = cases.getReference(cases.size() - 1).getDynamicObject();
        row->setProperty("frames", frames);
        row->setProperty("shownKeys", shownKeys);
        row->setProperty("visibilityChanges", trace.visibility);
        row->setProperty("moves", trace.moves);
        row->setProperty("movesWhileHidden", trace.hidden);
        row->setProperty("layoutMs", elapsed);
    };
    check("default device page isolates app and processing settings",v.mode.isVisible()&&v.period.isVisible()
        &&v.inputReceptionControl.isVisible()&&!v.oversampling.isVisible()&&!v.stayInTray.isVisible()&&!v.reserve.isVisible());
    check("minimum device controls have separate hit targets",noOverlap());
    check("minimum device render",v.screenshot(evidence.getChildFile("settings-devices-1040.png")).isEmpty());
    {
        const bool shown=v.isVisible();
        v.showSoundSettings(false); v.setVisible(true);
        v.setListeningFace(ListeningFace::compact);
        const auto hit=[&](juce::Component& control) {
            auto* target=v.getComponentAt(control.getBounds().getCentre());
            return control.isVisible() && v.getLocalBounds().contains(control.getBounds())
                && target && (&control==target || control.isParentOf(target));
        };
        const bool cold=hit(v.frontDevice)&&v.frontDevice.isEnabled()&&!v.output.isVisible()
            && v.frontDevice.getButtonText()=="Listening DAC";
        v.settingsSection=SettingsSection::application;
        v.frontDevice.onClick();
        v.frontDevice.onClick();
        dragPage("daily device controls move once without cycling hidden pages");
        bool fits=true;
        for (auto size : {juce::Point<int>(1040,720),{1170,750},{1380,780},{1792,928},{2056,1024},{1040,720}})
        {
            v.setSize(size.x,size.y); v.updateControls();
            fits &= v.dailySettings() && hit(v.output) && hit(v.settingsDevices) && hit(v.mode)
                && hit(v.rate) && hit(v.period) && hit(v.workspaceSystem) && hit(v.workspaceMixer)
                && hit(v.sampleFormat) && hit(v.bufferDetails) && !v.inputReceptionControl.isVisible()
                && !v.inputRateControl.isVisible() && !v.reserve.isVisible() && !v.prefill.isVisible()
                && !v.listeningSetup.isVisible() && v.mode.getHeight()>=48
                && !v.frontDevice.isVisible() && !v.signalButton.isVisible() && !v.workspaceNodes.isVisible()
                && !v.soundSettings.isVisible() && v.output.getSelectedId()==2 && noOverlap();
        }
        check("configured device name goes straight to the guarded output selector and format at all five sizes",
            cold && fits && isolated() && v.screenshot(evidence.getChildFile("daily-device-1040.png")).isEmpty());
        bool navFirst=true;
        for(auto size : {juce::Point<int>(844,620),{925,655},{1040,720},{1408,833},{2056,1024},{1040,720}})
        {
            v.setSize(size.x,size.y);
            v.updateControls();
            const auto devices=v.settingsDevices.getBounds(), processing=v.settingsProcessing.getBounds(),
                       application=v.settingsApplication.getBounds(), power=v.start.getBounds();
            for (auto* key : {&v.settingsProcessing,&v.settingsApplication,&v.settingsDevices})
            {
                key->onClick();
                auto& first = key==&v.settingsDevices ? static_cast<juce::Component&>(v.output)
                    : key==&v.settingsProcessing ? static_cast<juce::Component&>(v.oversampling)
                    : static_cast<juce::Component&>(v.stayInTray);
                navFirst &= noOverlap() && hit(*key) && hit(first)
                    && devices == v.settingsDevices.getBounds() && processing == v.settingsProcessing.getBounds()
                    && application == v.settingsApplication.getBounds() && power == v.start.getBounds()
                    && devices.getBottom() + 8 < first.getY() && devices.getY() > v.workspaceMixer.getBottom();
                if (v.inputActions.isVisible() && key!=&v.settingsDevices)
                    navFirst &= v.inputActions.getY() > first.getBottom() && hit(v.inputActions);
            }
        }
        check("fixed settings tabs precede the selected controls and keep the transport anchored at narrow and wide sizes",
            navFirst && isolated());
        const auto more=v.bufferDetails.getBounds();
        v.bufferDetails.onClick();
        const bool expanded=more==v.bufferDetails.getBounds()&&hit(v.inputReceptionControl)&&hit(v.listeningSetup)
            && hit(v.inputRateControl)&&hit(v.reserve)&&hit(v.prefill)&&hit(v.output)&&noOverlap()
            && v.screenshot(evidence.getChildFile("daily-device-details.png")).isEmpty();
        v.bufferDetails.onClick();
        check("input and buffer details toggle in place while the four output controls retain their values",
            expanded&&more==v.bufferDetails.getBounds()&&!v.inputReceptionControl.isVisible()
            &&!v.reserve.isVisible()&&hit(v.mode)&&hit(v.output)&&isolated()&&noOverlap());
        v.output.addComponentListener(&stableVisibility);
        v.updateControls();v.updateControls();
        v.output.removeComponentListener(&stableVisibility);
        check("settings polling does not replace the playback selector or issue any audio query",
              stableVisibility.changes==0 && hit(v.output) && isolated());
        v.settingsProcessing.onClick();
        const bool clean=hit(v.oversampling)&&!v.output.isVisible()&&noOverlap()&&isolated();
        v.settingsDevices.onClick();
        const bool back=hit(v.output)&&v.output.getSelectedId()==2;
        v.workspaceSystem.onClick();
        check("the selector leaves with its tab and returns home without applying preferences",
            clean && back && v.simpleListening() && hit(v.frontDevice) && !v.output.isVisible() && isolated());
        v.setVisible(shown);v.setListeningFace(ListeningFace::instrument);v.showSoundSettings(true);
    }
    v.bufferDetails.onClick();
    check("buffer disclosure reveals existing exact controls without applying values",v.reserve.isVisible()&&v.prefill.isVisible()&&isolated()&&noOverlap());
    check("expanded buffer render",v.screenshot(evidence.getChildFile("settings-buffer-1040.png")).isEmpty());
    v.settingsProcessing.onClick();
    check("one click reaches processing with format context and no preferences",v.oversampling.isVisible()&&v.srcPlanReadout.isVisible()
        &&v.srcPlanHelp.isVisible()&&!v.mode.isVisible()&&!v.period.isVisible()&&!v.stayInTray.isVisible()&&isolated());
    dragPage("processing controls move once without cycling hidden pages");
    check("minimum processing controls have separate hit targets",noOverlap());
    check("minimum processing render",v.screenshot(evidence.getChildFile("settings-processing-1040.png")).isEmpty());
    v.settingsApplication.onClick();
    check("application preferences are separate and directly reachable",v.stayInTray.isVisible()&&v.globalMuteOption.isVisible()
        &&v.globalMuteChordChoice.isVisible()&&v.appearanceButton.isVisible()&&!v.oversampling.isVisible()&&!v.inputReceptionControl.isVisible()&&isolated());
    dragPage("preferences move once without cycling hidden pages");
    check("minimum application controls have separate hit targets",noOverlap());
    check("minimum application render",v.screenshot(evidence.getChildFile("settings-application-1040.png")).isEmpty());
    v.showSoundSettings(false); check("settings controls never leak into the listening cabinet",!v.settingsDevices.isVisible()&&!v.bufferDetails.isVisible()&&!v.stayInTray.isVisible());
    v.showSoundSettings(true); check("reopening retains this window's view without persisting it",v.settingsSection==SettingsSection::application&&isolated());
    check("visible settings header offers close",v.soundSettings.getToggleState()
        &&v.soundSettings.getButtonText()==juce::String::fromUTF8("关闭设置"));
    v.showSignalInspector();
    check("measurement header offers settings while retaining the parked section",!v.soundSettings.getToggleState()
        &&v.soundSettings.getButtonText()==juce::String::fromUTF8("设置")
        &&v.settingsSection==SettingsSection::application&&isolated());
    v.updateControls();
    check("timer cannot restore a hidden settings close action",!v.soundSettings.getToggleState()
        &&v.soundSettings.getButtonText()==juce::String::fromUTF8("设置"));
    v.soundSettings.onClick();
    check("settings action returns directly to the retained section",v.inspection==Inspection::none
        &&v.settingsApplication.isVisible()&&v.stayInTray.isVisible()&&v.soundSettings.getToggleState()
        &&v.settingsSection==SettingsSection::application&&isolated());
    v.soundSettings.onClick();
    check("visible settings close action closes in one click",!v.advancedSettingsOpen
        &&!v.settingsApplication.isVisible()&&!v.soundSettings.getToggleState()&&isolated());
    v.showSoundSettings(true);
    v.pendingDefaultRecovery.message="Synthetic recovery needs attention";
    v.pendingDefaultRecovery.journal=evidence.getChildFile("not-a-real-journal.json"); v.pendingDefaultRecovery.recoverable=false;
    v.updateControls();
    bool recovery=true,stop=true;
    for(auto* b:{&v.settingsDevices,&v.settingsProcessing,&v.settingsApplication}) {
        b->onClick();
        recovery&=v.systemConnect.isVisible()&&v.soundRecovery.isVisible()&&!v.systemConnect.isEnabled();
        auto state=v.inputActionPresentation();state.testing=true;v.layoutInputActions(state);v.layoutSettingsControls();
        stop&=v.inputTestButton.isVisible()&&v.inputTestButton.isEnabled()&&!v.inputTestButton.getBounds().intersects(b->getBounds());
    }
    v.setSize(844,620);
    for(auto* b:{&v.settingsDevices,&v.settingsProcessing,&v.settingsApplication})
    {
        b->onClick();
        auto state=v.inputActionPresentation();
        state.testing=state.auxiliary=state.held=state.setup=state.urgent=state.fallback=true;
        v.layoutInputActions(state);
        for (auto* key : std::initializer_list<juce::Component*>{&v.inputActions,&v.systemConnect,&v.inputPairPlayback,&v.soundRecovery})
            stop &= key->isVisible() && key->getRight() < v.inputTestButton.getX()
                && key->getY() == v.inputTestButton.getY() && key->getWidth() >= 112;
        stop &= v.inputTestButton.isVisible() && v.inputTestButton.isEnabled() && noOverlap();
    }
    v.setSize(1040,720);
    check("real derived pending recovery stays outside every section",recovery);
    check("synthetic active Stop presentation survives section layout",stop);
    v.pendingDefaultRecovery={};v.bufferDetailsOpen=false;
    v.mode.setSelectedId(4,juce::dontSendNotification);
    v.selectedAsioDriver=L"{00000000-0000-0000-0000-000000000123}";
    v.asioDrivers={{v.selectedAsioDriver,L"Fixture ASIO"}};
    v.asioDriver.clear(juce::dontSendNotification);v.asioDriver.addItem("Fixture ASIO",1);v.asioDriver.setSelectedId(1,juce::dontSendNotification);
    v.asioInputMode=true;v.updateControls();v.settingsDevices.onClick();
    check("ASIO device page retains driver query native format and channels",v.asioDriver.isVisible()&&v.asioProbe.isVisible()
        &&v.asioLeft.isVisible()&&v.asioRight.isVisible()&&v.asioNativeFormat.isVisible()&&v.asioInputLeft.isVisible()
        &&v.asioInputRight.isVisible()&&!v.sampleFormat.isVisible()&&!probes&&!starts&&noOverlap());
    check("ASIO device render",v.screenshot(evidence.getChildFile("settings-asio-1040.png")).isEmpty());
    v.settingsProcessing.onClick();v.settingsApplication.onClick();v.settingsDevices.onClick();
    check("section navigation never probes the ASIO driver",!probes&&!queries&&!starts);
    v.settingsApplication.onClick();
    v.asioInputLeft.addComponentListener(&stableVisibility); stableVisibility.changes=0;
    v.updateControls(); v.updateControls();
    check("polling cannot briefly reshow hidden ASIO input controls",stableVisibility.changes==0&&!v.asioInputLeft.isVisible());
    v.asioInputLeft.removeComponentListener(&stableVisibility);
    const auto beforeConnection=juce::JSON::toString(v.configuration());
    v.showConnectionSetup();
    check("ASIO connection task explicitly opens device settings without probing",v.settingsSection==SettingsSection::devices
        &&v.asioDriver.isVisible()&&v.asioProbe.isVisible()&&!probes&&!queries&&!starts
        &&beforeConnection==juce::JSON::toString(v.configuration()));
    v.asioProbe.onClick();check("explicit driver query still reaches only the injected probe",probes==1&&!starts);
    v.setSize(1440,940);v.settingsProcessing.onClick();
    check("larger processing render and bounds",noOverlap()&&v.screenshot(evidence.getChildFile("settings-processing-1440.png")).isEmpty());
    auto developer=std::make_unique<SystemControlView>(false,true);developer->stopTimer();developer->setSize(1040,720);developer->showSoundSettings(true);
    developer->settingsProcessing.onClick();
    check("developer-only controls stay available in processing",developer->startupReserve.isVisible()&&developer->clockTracking.isVisible()
        &&!developer->srcPlanHelp.isVisible()&&!developer->startupReserve.getBounds().intersects(developer->srcPlanReadout.getBounds()));
    check("developer processing render",developer->screenshot(evidence.getChildFile("settings-developer-1040.png")).isEmpty());
    {
        auto bufferOwner=std::make_unique<SystemControlView>(false);auto& b=*bufferOwner;b.stopTimer();b.setSize(1040,720);
        b.preferencesFile=evidence.getChildFile("buffer-request-settings.json");b.stateRoot=evidence.getChildFile("buffer-request-routes");
        b.session=v.session;b.updateSessionTitle();b.endpoints={{L"buffer-input",L"Fixture receiver",EndpointFlow::capture},{L"buffer-output",L"Fixture DAC"}};
        b.source.clear(juce::dontSendNotification);b.source.addItem("Fixture receiver",1);b.source.setSelectedId(1,juce::dontSendNotification);
        b.output.clear(juce::dontSendNotification);b.output.addItem("Fixture DAC",2);b.output.setSelectedId(2,juce::dontSendNotification);
        b.inputOptions.supported=true;b.inputOptions.sampleRate=48000;b.inputOptions.channels=2;b.inputOptions.floatingPoint=true;
        b.inputOptions.containerBits=b.inputOptions.validBits=32;
        b.mode.setSelectedId(4,juce::dontSendNotification);b.selectedAsioDriver=L"{10234567-89AB-CDEF-0123-456789ABCDEF}";
        b.asioDrivers={{b.selectedAsioDriver,L"Fixture buffer driver"}};b.asioDriver.clear(juce::dontSendNotification);
        b.asioDriver.addItem("Fixture buffer driver",1);b.asioDriver.setSelectedId(1,juce::dontSendNotification);
        b.asioRate=48000;b.asioFrames=512;b.asioLeftChannel=0;b.asioRightChannel=1;
        AsioOutputInfo caps;caps.driverName="Fixture buffer driver";caps.minFrames=64;caps.maxFrames=2048;caps.preferredFrames=1024;caps.granularity=-1;
        caps.currentRate=48000;caps.supportedRates={48000};caps.channels={{0,32,24,false,"Left"},{1,32,24,false,"Right"}};
        int bufferProbes=0;b.asioProbeQuery=[&](const std::wstring& id,AsioOutputInfo& info,std::string&)
        {++bufferProbes;info=caps;return id==b.selectedAsioDriver;};
        const auto observeBuffer=[&]
        {
            auto* values=new juce::DynamicObject;
            values->setProperty("requestedFrames",b.asioFrames);values->setProperty("visibleFrames",b.period.getSelectedId());
            values->setProperty("preferenceFrames",b.preferences()["periodFrames"]);values->setProperty("configuredFrames",b.configuration()["periodFrames"]);
            values->setProperty("savedFrames",juce::JSON::parse(b.preferencesFile)["periodFrames"]);
            values->setProperty("startEnabled",b.start.isEnabled());values->setProperty("injectedQueries",bufferProbes);
            cases.getLast().getDynamicObject()->setProperty("bufferObservation",juce::var(values));
        };
        b.refreshAsioOutput();b.showSoundSettings(true);b.bufferDetails.onClick();b.updateControls();
        check("ASIO buffer callback fixture retains an unqueried explicit request",b.asioFrames==512 && !b.period.getSelectedId()
            && b.reserve.isVisible() && b.reserve.isEnabled() && b.prefill.isEnabled() && !bufferProbes);
        b.reserve.setSelectedId(8,juce::sendNotificationSync);
        check("processing reserve edit retains ASIO intent while unqueried route stays unprepared",b.reserve.getSelectedId()==8
            && b.asioFrames==512 && int(b.preferences()["periodFrames"])==512 && int(b.configuration()["periodFrames"])==0);
        observeBuffer();
        check("processing reserve callback persists the original ASIO buffer request",int(juce::JSON::parse(b.preferencesFile)["periodFrames"])==512);
        b.asioFrames=512;b.prefill.setSelectedId(4096,juce::sendNotificationSync);
        check("input prefill edit preserves unqueried ASIO buffer and its saved request",b.prefill.getSelectedId()==4096 && b.asioFrames==512
            && int(b.configuration()["periodFrames"])==0 && int(juce::JSON::parse(b.preferencesFile)["periodFrames"])==512);
        observeBuffer();
        check("unqueried buffer edits do not initialize driver or enable playback",!bufferProbes && !b.start.isEnabled() && b.probedAsioDriver.empty());
        b.probeAsioDriver();
        check("later explicit probe retains requested buffer instead of adopting driver preference",bufferProbes==1 && b.asioFrames==512
            && b.period.getSelectedId()==512 && int(b.configuration()["periodFrames"])==512 && int(juce::JSON::parse(b.preferencesFile)["periodFrames"])==512);
        observeBuffer();
        b.asioFrames=300;b.refreshAsioOutput();b.reserve.setSelectedId(9,juce::sendNotificationSync);
        check("processing reserve edit preserves unsupported ASIO buffer without fallback",b.asioFrames==300 && !b.period.getSelectedId()
            && int(b.preferences()["periodFrames"])==300 && int(b.configuration()["periodFrames"])==0);
        observeBuffer();
        b.asioFrames=300;b.refreshAsioOutput();b.prefill.setSelectedId(8192,juce::sendNotificationSync);
        check("input prefill edit preserves unsupported ASIO buffer in persisted settings",b.asioFrames==300 && !b.period.getSelectedId()
            && int(juce::JSON::parse(b.preferencesFile)["periodFrames"])==300);
        observeBuffer();
        check("unsupported ASIO buffer remains refused after unrelated edits",!b.start.isEnabled() && b.asioValidation().isNotEmpty() && bufferProbes==1);
        b.period.setSelectedId(1024,juce::sendNotificationSync);
        check("explicit period selector still changes ASIO buffer and saved request",b.asioFrames==1024
            && int(b.configuration()["periodFrames"])==1024 && int(juce::JSON::parse(b.preferencesFile)["periodFrames"])==1024);
        observeBuffer();
        b.mode.setSelectedId(1,juce::dontSendNotification);b.rate.clear(juce::dontSendNotification);b.rate.addItem("48000",48000);b.rate.setSelectedId(48000,juce::dontSendNotification);
        b.period.clear(juce::dontSendNotification);b.period.addItem("256",256);b.period.addItem("512",512);b.period.setSelectedId(512,juce::dontSendNotification);
        b.period.setSelectedId(256,juce::sendNotificationSync);
        check("WASAPI period changes keep their own buffer without erasing ASIO intent",int(b.configuration()["periodFrames"])==256 && b.asioFrames==1024);
        check("buffer callbacks retain driver rate channels and never create a route",b.asioRate==48000 && b.asioLeftChannel==0 && b.asioRightChannel==1
            && bufferProbes==1 && !b.ownsRoute() && !b.ownsAuthoring() && !b.controls.connected());
    }
    auto* report=new juce::DynamicObject;report->setProperty("cases",cases);report->setProperty("failed",failures);
    report->setProperty("scope","Production settings controls and their callbacks; fake capabilities/ASIO identities, injected explicit probe, synthetic Stop presentation. No audio, native source/default recovery or real driver probe.");
    return juce::var(report);
}
}
