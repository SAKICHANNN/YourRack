#include "ui/SystemControlView.h"
#include "audio/FactoryPresets.h"
#include <windows.h>

namespace aura {
juce::var SystemControlView::feedbackUsabilityChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const char* name, bool ok) {
        auto* c = new juce::DynamicObject; c->setProperty("name", name); c->setProperty("passed", ok);
        cases.add(juce::var(c)); failed += !ok;
    };
    const auto pump = [](const std::function<bool()>& done) {
        MSG m{}; const auto end = GetTickCount64() + 2500;
        while (!done() && GetTickCount64() < end)
            if (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message != WM_QUIT) { TranslateMessage(&m); DispatchMessageW(&m); }
            } else Sleep(1);
        return done();
    };
    auto storage = std::make_unique<SystemControlView>(false); auto& v = *storage;
    v.stopTimer(); v.setSize(1040, 720);
    v.preferencesFile = evidence.getChildFile("fixture-settings.json");
    v.stateRoot = evidence.getChildFile("fixture-routes");
    int queries = 0, starts = 0;
    v.sharedInputQuery = [&](const std::wstring&, EndpointFlow, bool) { ++queries; return InputOptions{}; };
    v.systemOutputReadyAction = [&] { ++starts; };
    v.observed.phase = RouteProcess::Phase::faulted; v.observed.cleanupComplete = true;
    v.observed.routeStatus = juce::JSON::parse(R"({"error":-2147467259,"workerInitializationErrorAvailable":true})");
    const auto reason = juce::String::fromUTF8("worker-fault · source=fixture");
    v.observed.routeStatus.getDynamicObject()->setProperty("reason", reason);
    const juce::String worker = juce::String::repeatedString("plugin-detail-", 30);
    v.observed.routeStatus.getDynamicObject()->setProperty("workerInitializationError", worker);
    v.updateControls(); v.resized();
    // JUCE exposes accessibility handlers only for components with a native
    // peer. This peer lives on the harness's private desktop, never the user's.
    v.addToDesktop(juce::ComponentPeer::windowIsTemporary); v.setVisible(true);
    const auto config = juce::JSON::toString(v.configuration()), prefs = juce::JSON::toString(v.preferences());
    const bool powerEnabled = v.start.isEnabled();
    const auto isolated = [&] { return !queries && !starts && config == juce::JSON::toString(v.configuration())
        && prefs == juce::JSON::toString(v.preferences()) && !v.preferencesFile.exists()
        && !v.route.snapshot().processId && !v.authoring.snapshot().processId && !v.defaultLease.active(); };
    check("status is a keyboard and accessible button without an extra toolbar",v.feedback.getWantsKeyboardFocus()
        && v.feedback.getAccessibilityHandler() != nullptr
        && v.feedback.getAccessibilityHandler()->getRole() == juce::AccessibilityRole::button);
    check("compact status retains full reason delimiter and bounded worker diagnostic",v.feedback.getText().contains(reason)
        && v.feedback.getText().contains("HRESULT 0x80004005") && v.feedback.getText().contains(worker.substring(0, 256)));
    {
        const juce::ScopedValueSetter<juce::var> failure(v.observed.routeStatus,
            juce::JSON::parse(R"({"phase":"faulted","reason":"worker-fault-during-stop","error":-2147023829,"sessionSnapshotSaved":false,"workerInitializationErrorAvailable":true,"workerInitializationError":"Session snapshot write failed: 112"})"));
        const auto saveTitle = juce::String::fromUTF8("磁盘空间不足，停播时未能保存机架");
        const auto originalStatus = juce::JSON::toString(v.observed.routeStatus);
        v.updateControls();
        check("a proven full disk on stop explains the unsaved rack in the main status",
            v.feedback.getText().startsWith(saveTitle)
            && v.feedback.getText().contains(juce::String::fromUTF8("上次保存的声音组合"))
            && v.feedback.getText().contains("HRESULT 0x8007042b")
            && juce::JSON::toString(v.observed.routeStatus) == originalStatus && isolated());
        auto* mutableStatus = v.observed.routeStatus.getDynamicObject();
        mutableStatus->setProperty("workerInitializationError", "Session snapshot flush failed: 39");
        v.updateControls();
        check("disk space guidance also covers failure to flush the snapshot",
            v.feedback.getText().startsWith(saveTitle));
        mutableStatus->setProperty("workerInitializationError", "Session snapshot write failed: 5");
        v.updateControls();
        check("other snapshot failures retain the original worker guidance",
            !v.feedback.getText().startsWith(saveTitle) && v.feedback.getText().contains("Session snapshot write failed: 5"));
    }
    v.updateControls();
    check("minimum fault cabinet render",v.screenshot(evidence.getChildFile("feedback-fault-1040.png")).isEmpty());
    v.feedback.triggerClick();
    check("actual status click reaches the existing measurement view directly",pump([&] { return v.inspection == Inspection::signal && v.signalInspector != nullptr; }));
    if (!v.signalInspector) { auto* result = new juce::DynamicObject; result->setProperty("cases",cases); result->setProperty("failed",failed); return juce::var(result); }
    auto& panel = *v.signalInspector;
    const auto details = panel.status.text.getText();
    check("complete current message is readable first with no delimiter parsing",details.contains(reason)
        && details.contains(worker.substring(0, 256)) && details.contains("HRESULT 0x80004005") && details.contains("\n\n")
        && panel.status.text.isReadOnly() && panel.viewport.getViewArea().contains(panel.status.getBounds())
        && panel.showingListeningFeedback() && !panel.inspector.isShowing() && !panel.loopback.isShowing());
    check("details are a same-window nonmodal instrument",juce::Component::getCurrentlyModalComponent() == nullptr
        && panel.getParentComponent() == &v && panel.status.text.getComponentEffect() != nullptr);
    check("power remains directly visible with its original enable guard",v.start.isVisible() && v.start.isEnabled() == powerEnabled
        && !panel.getBounds().intersects(v.start.getBounds()) && !v.feedback.getBounds().intersects(v.start.getBounds()));
    check("reading fault details has no configuration or audio side effects",isolated());
    panel.status.text.setHighlightedRegion({10, 30});
    const auto selection = panel.status.text.getHighlightedRegion();
    v.updateControls(); v.updateControls();
    check("identical publications preserve selected text in the focused diagnostics",
        panel.status.text.getHighlightedRegion() == selection && panel.viewport.getViewPositionY() == 0 && isolated());
    v.feedback.triggerClick();
    check("clicking status again locates the advice instead of toggling measurement closed",pump([&] { return panel.viewport.getViewArea().contains(panel.status.getBounds()); })
        && v.inspection == Inspection::signal && isolated());
    check("minimum readable diagnostic render",v.screenshot(evidence.getChildFile("feedback-details-1040.png")).isEmpty());
    v.hideInspection(); v.showSoundSettings(true); v.selectSettingsSection(SettingsSection::processing);
    check("fault advice remains directly reachable from settings",v.feedback.isVisible() && v.feedback.isEnabled());
    const bool enter = v.feedback.keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
    check("Enter opens advice from settings using safe workspace navigation",enter && pump([&] { return v.inspection == Inspection::signal; })
        && !v.settingsProcessing.isVisible() && panel.status.text.getText() == details && isolated());
    const auto escape = juce::KeyPress(juce::KeyPress::escapeKey);
    const bool escaped = !panel.status.text.keyPressed(escape) && v.keyPressed(escape);
    check("Escape returns from details without changing the audio configuration",escaped && v.inspection == Inspection::none && isolated());
    const bool space = v.feedback.keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
    check("Space provides the same status action",space && pump([&] { return v.inspection == Inspection::signal; }) && isolated());
    v.hideInspection();
    const bool accessible = v.feedback.getAccessibilityHandler() != nullptr
        && v.feedback.getAccessibilityHandler()->getActions().invoke(juce::AccessibilityActionType::press);
    check("assistive press uses the same native button path",accessible && pump([&] { return v.inspection == Inspection::signal; }) && isolated());
    v.observed = {}; v.notice = juce::String::fromUTF8("设备配置保留。请核对输入与输出。 · 原因内也有 · 分隔符。");
    v.updateControls();
    check("new nonfault notice replaces old fault without retaining stale diagnosis",panel.status.text.getText() == v.feedback.getTooltip()
        && panel.status.text.getText() == v.notice && !panel.status.text.getText().contains("worker-fault") && isolated());
    v.setSize(1440, 940);
    check("larger detail view keeps complete status visible",panel.viewport.getViewArea().contains(panel.status.getBounds())
        && !panel.getBounds().intersects(v.start.getBounds()) && isolated());
    check("larger diagnostic render",v.screenshot(evidence.getChildFile("feedback-details-1440.png")).isEmpty());
    v.setSize(1040, 720);
    v.signalButton.triggerClick();
    check("measurement button opens the readout top without changing configuration",pump([&] {
        return !panel.showingListeningFeedback() && panel.viewport.getViewPositionY() == 0;
    }) && panel.inspector.getY() == 0 && panel.inspector.isShowing() && panel.loopback.isShowing() && isolated());
    check("minimum measurement readout render",v.screenshot(evidence.getChildFile("measurement-readouts-1040.png")).isEmpty());
    const auto key = [&](const char* id) { return dynamic_cast<juce::Button*>(panel.inspector.findChildWithID(id)); };
    auto* timing = key("recordNextTransportTiming");
    auto* digital = key("showDigitalLoopback");
    auto* back = dynamic_cast<juce::Button*>(panel.stack.findChildWithID("returnFromLoopback"));
    check("before first playback both measurement actions are on screen, without empty readings",
        panel.inspector.waitingForFirstRun() && timing && timing->isShowing() && timing->isEnabled()
        && digital && digital->isShowing() && back && !panel.status.isShowing()
        && panel.viewport.getViewArea().contains(panel.inspector.getBounds())
        && !timing->getBounds().intersects(digital->getBounds()) && timing->getHeight() >= 40
        && digital->getHeight() >= 40 && isolated());
    if (timing && timing->isEnabled()) timing->triggerClick();
    check("arming the next timing check clearly offers cancellation and does not start playback",
        pump([&] { return v.recordNextTransportTiming && timing && timing->getToggleState(); })
        && timing->getButtonText().contains(juce::String::fromUTF8("取消"))
        && v.screenshot(evidence.getChildFile("measurement-armed-1040.png")).isEmpty() && isolated());
    if (timing && timing->isEnabled()) timing->triggerClick();
    check("cancel returns to idle without changing audio settings",
        pump([&] { return !v.recordNextTransportTiming && timing && !timing->getToggleState(); }) && isolated());
    if (digital) digital->triggerClick();
    check("digital loopback jump keeps the return key and the full instrument in reach",
        pump([&] { return back && back->isShowing() && panel.viewport.getViewArea().contains(back->getBounds())
            && panel.viewport.getViewArea().contains(panel.loopback.getBounds()); })
        && v.screenshot(evidence.getChildFile("measurement-digital-1040.png")).isEmpty() && isolated());
    if (back) back->triggerClick();
    check("one click returns from digital loopback to the timing check",
        pump([&] { return panel.viewport.getViewPositionY() == 0 && panel.inspector.isShowing(); }) && isolated());
    v.feedback.triggerClick();
    check("details button returns from readouts to complete fault or notice",pump([&] {
        return panel.showingListeningFeedback() && panel.viewport.getViewArea().contains(panel.status.getBounds());
    }) && panel.status.text.getText() == v.notice && !panel.loopback.isShowing() && isolated());
    check("diagnostics offer first-time system setup while playback is unavailable",
        v.start.isShowing() && v.start.isEnabled() && v.validation().isNotEmpty()
        && v.start.getButtonText() == juce::String::fromUTF8("设置系统声音"));
    if (v.start.isEnabled()) v.start.triggerClick();
    check("the diagnostics power key opens wiring without starting playback",
        pump([&] { return v.inspection == Inspection::wiring; })
        && v.systemWiring && v.inspectionReturn.getButtonText() == juce::String::fromUTF8("返回状态")
        && isolated());
    v.inspectionReturn.triggerClick();
    check("return from first-time wiring restores the status and the setup key",
        pump([&] { return v.inspection == Inspection::signal; }) && panel.showingListeningFeedback()
        && v.start.isShowing() && v.start.isEnabled()
        && v.start.getButtonText() == juce::String::fromUTF8("设置系统声音") && isolated());
    v.closing = true; v.updateControls();
    check("closing disables the status action and power key", !v.feedback.isEnabled() && !v.start.isEnabled());
    v.closing = false; v.observed = {};
    {
        // A published saved-reprepare state, not actual plugin failure or
        // checkpoint admission. Endpoint/query results remain synthetic.
        auto saved = std::make_unique<SystemControlView>(false); auto& r = *saved;
        r.stopTimer(); r.setSize(1040,720);
        r.stateRoot=evidence.getChildFile("reprepare-routes");
        r.preferencesFile=evidence.getChildFile("reprepare-settings.json");
        r.routeDirectory=r.stateRoot.getChildFile("saved");r.routeDirectory.createDirectory();
        r.session=r.routeDirectory.getChildFile("worker-session.aura");
        juce::String error;const bool written=r.session.replaceWithText(juce::JSON::toString(makeFactoryPreset("neutral",error)));
        r.endpoints={{L"reprepare-input",L"Virtual playback",EndpointFlow::render},{L"reprepare-output",L"Headphones",EndpointFlow::render}};
        r.source.clear(juce::dontSendNotification);r.output.clear(juce::dontSendNotification);
        r.source.addItem("Virtual playback",1);r.output.addItem("Headphones",2);
        r.source.setSelectedId(1,juce::dontSendNotification);r.output.setSelectedId(2,juce::dontSendNotification);
        r.mode.setSelectedId(1,juce::dontSendNotification);
        r.rate.clear(juce::dontSendNotification);r.rate.addItem("48 kHz",48000);r.rate.setSelectedId(48000,juce::dontSendNotification);
        r.period.clear(juce::dontSendNotification);r.period.addItem("256",256);r.period.setSelectedId(256,juce::dontSendNotification);
        r.reserve.setSelectedId(16,juce::dontSendNotification);r.prefill.setSelectedId(8192,juce::dontSendNotification);
        r.exclusiveInput=r.inputPcm24In32=r.stereoDownmix=false;r.inputPeriodFrames=r.inputSampleRate=0;
        r.inputOptions={};r.inputOptions.supported=true;r.inputOptions.sampleRate=48000;r.inputOptions.channels=2;
        r.inputOptions.floatingPoint=true;r.inputOptions.containerBits=r.inputOptions.validBits=32;
        r.options={};r.options.supported=true;r.options.sampleRate=48000;r.options.periods={256};
        r.lastSystemOutput=SystemOutputBinding{"reprepare-input","reprepare-input","reprepare-output","loopback"};
        r.observed.phase=RouteProcess::Phase::faulted;r.observed.cleanupComplete=true;
        r.observed.routeStatus=juce::JSON::parse(R"({"phase":"faulted","reason":"worker-fault","error":-2147023897,"workerGeneration":"0","workerInitializationErrorAvailable":true,"workerInitializationError":"Plugin latency or configuration changed; stopped preparation is required.","sessionSnapshotReprepare":true})");
        r.snapshotAccepted=true;r.notice=juce::String::fromUTF8("插件设置已保存；再次启动会重新准备插件和并联延迟对齐。");int requested=0;
        r.systemOutputReadyAction=[&]{++requested;};
        r.updateSessionTitle();r.updateControls();r.resized();
        const auto settings=juce::JSON::toString(r.configuration());const auto bytes=r.session.loadFileAsString();
        const auto truthfulRestart=[&] {return r.start.isVisible()&&r.start.isEnabled()
            &&r.feedback.getText().contains(juce::String::fromUTF8("点击「")+r.start.getButtonText()+juce::String::fromUTF8("」"))
            &&!r.feedback.getText().contains(r.systemConnect.getButtonText());};
        check("saved plugin recovery fixture is complete and uses existing main power",written&&error.isEmpty()&&r.validation().isEmpty()
            &&r.previousSystemOutputMatches()&&r.start.getButtonText()==juce::String::fromUTF8("重新启动")&&truthfulRestart());
        {
            const juce::ScopedValueSetter<juce::var> alternate(r.observed.routeStatus, r.observed.routeStatus.clone());
            auto* recovery = r.observed.routeStatus.getDynamicObject();
            recovery->setProperty("reason", "render-fault");
            recovery->setProperty("error", juce::int64(HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED)));
            recovery->setProperty("sessionSnapshotReprepare", false);
            r.updateControls();
            const auto latencyChanged = juce::String::fromUTF8("插件延迟或处理配置已改变");
            const bool noSavedEvidence = !r.feedback.getText().contains(latencyChanged);
            recovery->setProperty("sessionSnapshotReprepare", true);
            r.updateControls();
            check("a proved plugin reprepare behind a render fault still offers the visible restart and keeps its original code",
                noSavedEvidence && r.feedback.getText().contains(latencyChanged)
                && r.feedback.getText().contains("8007042b") && truthfulRestart());
        }
        r.updateControls();
        r.feedback.triggerClick();
        check("measurement recovery names its visible power rather than a hidden input relay",pump([&]{return r.inspection==Inspection::signal&&r.signalInspector;})
            &&!r.systemConnect.isVisible()&&truthfulRestart()&&r.signalInspector->status.text.getText().contains(juce::String::fromUTF8("点击「重新启动」"))
            &&r.signalInspector->viewport.getViewArea().contains(r.signalInspector->status.getBounds()));
        check("saved plugin recovery detail renders at minimum size",r.screenshot(evidence.getChildFile("feedback-reprepare-details.png")).isEmpty());
        r.showSystemWiring();
        const auto wiringRestart = [&]
        {
            return r.inspection==Inspection::wiring && r.systemWiring && !r.systemConnect.isVisible() && !r.start.isVisible()
                && r.systemWiring->prepare.isVisible() && r.systemWiring->prepare.isEnabled()
                && r.feedback.getText().contains(juce::String::fromUTF8("准备接线后开始监听"))
                && !r.feedback.getText().contains(juce::String::fromUTF8("点击「重新启动」"));
        };
        check("wiring recovery points to the local preparation action instead of hidden power",wiringRestart());
        check("saved plugin recovery wiring renders at minimum size",r.screenshot(evidence.getChildFile("feedback-reprepare-wiring.png")).isEmpty());
        r.output.setSelectedId(0,juce::dontSendNotification);r.updateControls();
        check("invalid output recovery explains the configuration instead of inviting a disabled restart",!r.start.isEnabled()
            &&r.feedback.getText().contains(r.validation())&&r.feedback.getText().contains(juce::String::fromUTF8("先在「系统输出」"))
            &&!r.feedback.getText().contains(juce::String::fromUTF8("点击「"))&&!r.feedback.getText().contains(juce::String::fromUTF8("点击重新启动"))
            &&r.feedback.getText().contains("worker-fault"));
        r.output.setSelectedId(2,juce::dontSendNotification);r.bufferPreparing=true;r.updateControls();
        check("busy recovery retains saved state without advertising an available restart",!r.start.isEnabled()
            &&r.feedback.getText().contains(juce::String::fromUTF8("先完成当前操作"))&&!r.feedback.getText().contains(juce::String::fromUTF8("点击「")));
        r.bufferPreparing=false;r.updateControls();
        check("ready recovery returns after configuration repair without starting or rewriting the saved preset",wiringRestart()
            &&settings==juce::JSON::toString(r.configuration())&&bytes==r.session.loadFileAsString()&&!requested
            &&!r.route.snapshot().processId&&!r.authoring.snapshot().processId&&!r.defaultLease.active()&&!r.preferencesFile.exists());
        r.observed={};
    }
    auto* result = new juce::DynamicObject; result->setProperty("cases",cases); result->setProperty("failed",failed);
    result->setProperty("scope","Production component navigation and synthetic published error. No actual fault, audio worker, Stop execution, device probing or default-device writes.");
    return juce::var(result);
}
}
