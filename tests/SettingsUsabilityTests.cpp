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
    check("default device page isolates app and processing settings",v.mode.isVisible()&&v.period.isVisible()
        &&v.inputReceptionControl.isVisible()&&!v.oversampling.isVisible()&&!v.stayInTray.isVisible()&&!v.reserve.isVisible());
    check("minimum device controls have separate hit targets",noOverlap());
    check("minimum device render",v.screenshot(evidence.getChildFile("settings-devices-1040.png")).isEmpty());
    v.bufferDetails.onClick();
    check("buffer disclosure reveals existing exact controls without applying values",v.reserve.isVisible()&&v.prefill.isVisible()&&isolated()&&noOverlap());
    check("expanded buffer render",v.screenshot(evidence.getChildFile("settings-buffer-1040.png")).isEmpty());
    v.settingsProcessing.onClick();
    check("one click reaches processing with format context and no preferences",v.oversampling.isVisible()&&v.srcPlanReadout.isVisible()
        &&v.srcPlanHelp.isVisible()&&!v.mode.isVisible()&&!v.period.isVisible()&&!v.stayInTray.isVisible()&&isolated());
    check("minimum processing controls have separate hit targets",noOverlap());
    check("minimum processing render",v.screenshot(evidence.getChildFile("settings-processing-1040.png")).isEmpty());
    v.settingsApplication.onClick();
    check("application preferences are separate and directly reachable",v.stayInTray.isVisible()&&v.globalMuteOption.isVisible()
        &&v.globalMuteChordChoice.isVisible()&&v.appearanceButton.isVisible()&&!v.oversampling.isVisible()&&!v.inputReceptionControl.isVisible()&&isolated());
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
