#include <cmath>
#include "audio/SpectralProcessor.h"
#include "audio/ColorProcessor.h"
#include "audio/PluginDiscovery.h"
#include "audio/ChannelAlignmentProcessor.h"
#include "audio/FactoryPresets.h"
#include "transport/DspWorker.h"
#include "ui/NativeEditorWake.h"
#include "transport/SystemRoute.h"
#include "transport/AsioOutput.h"
#include "transport/DefaultOutputLease.h"
#include "transport/InputTestSignal.h"
#include "measurement/windows/AsioLoopbackProbe.h"
#include "measurement/SavedRackLoopbackProcessor.h"
#include "app/SystemPlaybackProbe.h"
#include "app/ApoRackProfile.h"
#include "app/UiExitBudget.h"
#include "app/LoginStartup.h"
#include "app/PlaybackDataPaths.h"
#include "ui/IngressSetupWindow.h"
#include "IngressScriptIdentity.h"
#include <juce_cryptography/juce_cryptography.h>
#include "ui/RackView.h"
#include "../../tests/BranchConnectionTests.h"
#include "../../tests/PreparedTopologyProbe.h"
#include "ui/SystemControlView.h"
#include "../../tests/WorkspaceRenderChecks.h"
#include "../../tests/DrawerEditorLayoutChecks.h"
#include "../../tests/CameraCardCacheChecks.h"
#include "../../tests/NativeEmptyHostChecks.h"
#include "../../tests/SelectionDamageChecks.h"
#include "../../tests/FixedTerminalChecks.h"
#include "../../tests/ColourEditorLayoutChecks.h"
#include "../../tests/CompressorEditorLayoutChecks.h"
#include "../../tests/SpectralEditorLayoutChecks.h"
#include "../../tests/ParametricEqEditorLayoutChecks.h"
#include "../../tests/SpectralPaintChecks.h"
#include "../../tests/PatchClipPaintChecks.h"
#include "ui/FactoryPresetMenu.h"
#include <numbers>
namespace aura { juce::var runWorkspaceNativeWorkflow(const juce::File&); }
#if defined(AURA_CLAP_GUI_FIXTURE_PATH)
namespace aura { juce::var runClapGuiTests(const juce::File&); }
#endif
#include "ui/SessionAuthoring.h"
#include "../../tests/AuthoringUiGuardTests.h"
#include "ui/BuiltinEditor.h"
#include "ui/DesktopTray.h"

namespace aura { juce::var runSignalMeterCadenceTests(const juce::File&, const juce::File&, const juce::File&); }
namespace aura { juce::var runWorkerControlIntegrationTests(const juce::File&, const juce::File&); }
namespace aura { juce::var runSavedRackLoopbackTests(); }
namespace aura { juce::var runListeningSetupDropChecks(const juce::File&, const juce::File&); }
namespace aura { juce::var runInstalledIngressUiChecks(const juce::File&); }
namespace aura { juce::var runCaptureFaultShutdownCheck(const juce::File&, const juce::File&, const juce::File&); }
namespace aura { juce::var runAuthoringEmbedTests(const juce::File&, const juce::File&); }
namespace aura { juce::var runWorkerEditorEmbedTests(const juce::File&, const juce::File&, const juce::File& = {}); }
namespace aura { juce::var runRateIntegrationTests(const juce::File&, const juce::File&, bool highRatesOnly = false); }
namespace aura { juce::var runChannelAlignmentTests(); }
namespace aura { juce::var runChannelAlignmentProfileChecks(const juce::File&); }
namespace aura { juce::var runSpectrumTests(const juce::File&); }
namespace aura { juce::var runAuthoringUndoTests(); }
namespace aura { juce::var runLiveSessionTests(const juce::File&, const juce::File&); }
namespace aura { juce::var runGlobalMuteHotkeyTests(bool inputDesktopFixture, GlobalMuteHotkey::Chord chord); }
namespace aura { juce::var runGraphRouteIntegrationTests(const juce::File&, const juce::File&); }
namespace aura { juce::var runMatrixIrHeadroomTests(); juce::var runMatrixIrHeadroomEditorTests(const juce::File&); }
namespace aura { juce::var runIntuitiveComparisonTests(const juce::File&); }
namespace aura { juce::var runClapSteppedParameterTests(const juce::File&); }
#if AURA_CONTROL_FORMAT_FIXTURES
namespace aura { juce::var runStateCaptureTests(const juce::File&, const juce::File&); }
#endif

namespace
{
// Bounded signal diagnosis with the ordinary saved graph. No devices or editors.
juce::var sessionToneProbe(const juce::File& file, double frequency)
{
    auto* result = new juce::DynamicObject();
    juce::var report(result);
    result->setProperty("scope", "Offline saved-graph frequency response only; not system-route, acoustic or universal plugin qualification.");
    result->setProperty("sampleRate", 48000); result->setProperty("frequencyHz", frequency);
    result->setProperty("sourcePeak", 518.0 / 32768);
    result->setProperty("renderSeconds", 5); result->setProperty("measurementStartSeconds", 4);
    auto fail = [&](const juce::String& error) { result->setProperty("error", error); result->setProperty("passed", false); return report; };
    if (!std::isfinite(frequency) || frequency < 20 || frequency > 20000)
        return fail("Frequency must be finite and between 20 and 20000 Hz.");
    if (!file.existsAsFile() || file.getSize() <= 0 || file.getSize() > 32 * 1024 * 1024)
        return fail("Session missing or larger than 32 MiB.");
    juce::var state;
    if (juce::JSON::parse(file.loadFileAsString(), state).failed()) return fail("Invalid session JSON.");
    aura::PluginLibrary library; aura::ProcessGraph graph;
    auto error = graph.loadSession(state, library);
    if (error.isNotEmpty() || graph.hasBlockingMissing()) return fail(error.isNotEmpty() ? error : "Missing processor; no response measured.");
    // Public parameter evidence from fresh instances, distinct from opaque
    // vendor getState bytes. Offline diagnosis only; never touch device state.
    auto snapshotParameters = [&]()
    {
        juce::Array<juce::var> plugins;
        for (const auto& lane : graph.lanes)
            for (const auto& slot : lane->slots)
            {
                auto* plugin = new juce::DynamicObject();
                plugin->setProperty("instanceId", slot->instanceId);
                plugin->setProperty("identity", slot->identity);
                plugin->setProperty("name", slot->processor ? slot->processor->getName() : slot->description.name);
                if (slot->offlineExcluded) plugin->setProperty("offlineExcluded", true);
                plugin->setProperty("hostBypass", slot->bypass.load());
                juce::Array<juce::var> parameters;
                if (slot->processor) for (auto* parameter : slot->processor->getParameters())
                {
                    auto* value = new juce::DynamicObject();
                    const auto* hosted = dynamic_cast<const juce::HostedAudioProcessorParameter*>(parameter);
                    value->setProperty("id", hosted ? hosted->getParameterID() : juce::String());
                    value->setProperty("name", parameter->getName(128));
                    const auto normalized = parameter->getValue();
                    value->setProperty("finite", std::isfinite(normalized));
                    if (std::isfinite(normalized)) value->setProperty("normalizedValue", normalized);
                    parameters.add(juce::var(value));
                }
                plugin->setProperty("parameters", parameters); plugins.add(juce::var(plugin));
            }
        return juce::var(plugins);
    };
    result->setProperty("parametersAfterLoad", snapshotParameters());
    error = graph.prepare(48000, 256);
    if (error.isNotEmpty()) return fail(error);
    result->setProperty("parametersAfterPrepare", snapshotParameters());
    std::array<float, 256> input{}, left{}, right{};
    const float* in[]{input.data(), input.data()}; float* out[]{left.data(), right.data()};
    std::vector<double> branchPeaks(graph.lanes.size(), 0);
    double energy = 0, peak = 0; uint64_t measured = 0;
    constexpr uint64_t total = 5 * 48000, start = 4 * 48000;
    for (uint64_t frame = 0; frame < total; frame += 256)
    {
        const int count = int(std::min<uint64_t>(256, total - frame));
        for (int n = 0; n < count; ++n)
            input[size_t(n)] = float((518.0 / 32768) * std::sin(2 * std::numbers::pi * frequency * double(frame + n) / 48000));
        graph.process(in, 2, out, 2, count);
        for (int n = 0; n < count; ++n)
        {
            if (!std::isfinite(left[size_t(n)]) || !std::isfinite(right[size_t(n)]))
            { graph.release(); return fail("Nonfinite graph output."); }
            if (frame + uint64_t(n) >= start)
            {
                energy += double(left[size_t(n)]) * left[size_t(n)] + double(right[size_t(n)]) * right[size_t(n)];
                peak = std::max(peak, double(std::max(std::abs(left[size_t(n)]), std::abs(right[size_t(n)]))));
                ++measured;
            }
        }
        if (frame >= start)
            for (size_t lane = 0; lane < graph.lanes.size(); ++lane)
                branchPeaks[lane] = std::max(branchPeaks[lane], double(graph.lanes[lane]->peak.load()));
    }
    const auto pluginError = graph.pluginFailure();
    if (pluginError.isNotEmpty()) { graph.release(); return fail(pluginError); }
    result->setProperty("outputRms", std::sqrt(energy / (2 * measured)));
    result->setProperty("outputPeak", peak); result->setProperty("measuredFrames", juce::int64(measured));
    result->setProperty("graphLatencyFrames", graph.pdcLatency);
    juce::Array<juce::var> branches;
    for (size_t lane = 0; lane < graph.lanes.size(); ++lane)
    {
        auto* value = new juce::DynamicObject(); value->setProperty("name", graph.lanes[lane]->name);
        value->setProperty("peak", branchPeaks[lane]); branches.add(juce::var(value));
    }
    result->setProperty("branches", branches);
    result->setProperty("passed", measured == 48000 && graph.nonFiniteSamples.load() == 0 && !graph.needsReprepare());
    graph.release();
    result->setProperty("parametersAfterRelease", snapshotParameters());
    return report;
}
// JUCE positions the window's direct child in client coordinates. Keep it
// untransformed and fit only the cabinet inside it, leaving other windows,
// plugin editors and the desktop's DPI setting alone.
class DesktopCabinet final : public juce::Component
{
  public:
    DesktopCabinet(bool rememberSettings, bool developerControls, const juce::File& playbackData)
        : smallDesk(!developerControls), panel(rememberSettings, developerControls, playbackData)
    {
        if (!developerControls) panel.setListeningFace(aura::SystemControlView::ListeningFace::compact);
        addAndMakeVisible(panel);
        setSize(panel.getWidth(), panel.getHeight());
    }
    using Panel = aura::SystemControlView;
    static constexpr int minimumWidth = Panel::fullDeskWidth, minimumHeight = Panel::fullDeskHeight;
    const bool smallDesk;
    static juce::Rectangle<int> initialBounds(juce::Rectangle<int> work, juce::BorderSize<int> frame)
    {
        // The title bar can be much taller than the lower resize border.
        const auto normal = work.withSizeKeepingCentre(1280, 840);
        if (work.contains(frame.addedTo(normal))) return normal;
        const auto available = frame.subtractedFrom(work.reduced(8));
        if (available.isEmpty()) return normal;
        return available.withSizeKeepingCentre(juce::jmin(1280, available.getWidth()),
                                               juce::jmin(840, available.getHeight()));
    }
    // A display change can leave the title bar or the bottom transport
    // outside the desktop. A complete span across two screens is valid.
    static juce::Rectangle<int> recoverBounds(juce::Rectangle<int> client,
        juce::BorderSize<int> frame, const juce::RectangleList<int>& areas, juce::Rectangle<int> nearest)
    {
        const auto outer = frame.addedTo(client);
        if (client.isEmpty() || nearest.isEmpty() || areas.isEmpty() || areas.containsRectangle(outer)) return client;
        const auto room = frame.subtractedFrom(nearest.reduced(8));
        if (room.isEmpty()) return client;
        const int w = juce::jmin(client.getWidth(), room.getWidth());
        const int h = juce::jmin(client.getHeight(), room.getHeight());
        return outer.intersects(nearest) ? client.withSize(w, h).constrainedWithin(room)
                                         : room.withSizeKeepingCentre(w, h);
    }
    void resized() override { panel.fitDesktopArea(getWidth(), getHeight()); }
    aura::SystemControlView panel;
};

class MainWindow final : public juce::DocumentWindow, private juce::AsyncUpdater
{
  public:
    explicit MainWindow(bool developmentRack = false, bool rememberSettings = true, bool developerControls = false,
                        bool showImmediately = true, const juce::File& playbackData = {}) : DocumentWindow(juce::String::fromUTF8(developmentRack ? "YourRack · Development rack" : developerControls ? "YourRack · Developer system output" : "YourRack · System output"), juce::Colour(0xff101315), allButtons)
    {
        setUsingNativeTitleBar(true);
        if (developmentRack) setContentOwned(new aura::RackView(), true);
        else setContentOwned(new DesktopCabinet(rememberSettings, developerControls, playbackData), true);
        setResizable(true, false);
        const auto* primary = juce::Desktop::getInstance().getDisplays().getPrimaryDisplay();
        if (!developmentRack && primary && getPeer())
            fitDesktop(primary->userBounds.toNearestInt());
        else
        {
            setResizeLimits(developmentRack ? 1100 : DesktopCabinet::minimumWidth,
                            developmentRack ? 740 : DesktopCabinet::minimumHeight, 2560, 1600);
            centreWithSize(developmentRack ? 1440 : 1280, developmentRack ? 940 : 840);
        }
        setVisible(showImmediately);
        followDisplays = !developmentRack && !developerControls;
    }
    void fitDesktop(juce::Rectangle<int> work)
    {
        const auto frame = getPeer()->getFrameSize();
        const auto initial = DesktopCabinet::initialBounds(work, frame);
        const auto minimum = minimumOuter(frame, initial);
        setResizeLimits(minimum.getWidth(), minimum.getHeight(), 2560, 1600);
        setBounds(initial);
    }
    void recoverDesktop(const juce::RectangleList<int>& areas, juce::Rectangle<int> nearest)
    {
        if (!getPeer() || nearest.isEmpty() || areas.isEmpty() || isFullScreen() || isMinimised() || isKioskMode()) return;
        const auto frame = getPeer()->getFrameSize();
        const auto next = DesktopCabinet::recoverBounds(getBounds(), frame, areas, nearest);
        const auto minimum = minimumOuter(frame, next);
        // Updating the constrainer directly avoids a second window move
        // and preserves a deliberately small window on a larger display.
        if (auto* limits = getConstrainer()) limits->setMinimumSize(minimum.getWidth(), minimum.getHeight());
        if (next != getBounds()) setBounds(next);
    }
    aura::SystemControlView* systemControl() const
    {
        auto* cabinet = dynamic_cast<DesktopCabinet*>(getContentComponent());
        return cabinet ? &cabinet->panel : nullptr;
    }
    bool requestClose()
    {
        auto* control = systemControl();
        return !control || control->requestClose();
    }
    bool canClose() const
    {
        auto* control = systemControl();
        return !control || control->canClose();
    }
    bool hasEditingDraft() const
    {
        const auto* control = systemControl();
        return control && control->hasEditingDraft();
    }
    bool uiTeardownFallbackSafe() const
    {
        auto* control = systemControl();
        return control && control->uiTeardownFallbackSafe();
    }
    std::function<void()> onWindowClose;
    bool closeToTrayEnabled() const
    {
        const auto* control = systemControl();
        return control && control->closeToTrayEnabled();
    }
    juce::String backgroundStatus() const
    {
        const auto* control = systemControl();
        return control ? control->backgroundStatus() : juce::String();
    }
    aura::DesktopTray::MuteAction backgroundMuteAction()
    {
        auto* control = systemControl();
        return control ? control->backgroundMuteAction() : aura::DesktopTray::MuteAction{};
    }
    aura::DesktopTray::Interruption backgroundInterruption() const
    {
        const auto* control = systemControl();
        return control ? control->backgroundInterruption() : aura::DesktopTray::Interruption{};
    }
    aura::DesktopTray::SystemOutputAction backgroundSystemOutputAction()
    {
        auto* control = systemControl();
        return control ? control->backgroundSystemOutputAction() : aura::DesktopTray::SystemOutputAction{};
    }
    bool loginConnectionConfigured() const
    {
        const auto* control = systemControl();
        return control && control->loginConnectionConfigured();
    }
    void cancelLoginConnection()
    {
        if (auto* control = systemControl()) control->cancelLoginConnection();
    }
    void systemPowerChanged(bool suspended)
    {
        if (auto* control = systemControl()) control->systemPowerChanged(suspended);
    }
    void beginLoginConnection(bool trayAvailable)
    {
        if (auto* control = systemControl())
        {
            if (!trayAvailable)
            {
                control->loginConnectionUnavailable(juce::String::fromUTF8("托盘未就绪，本次保持停止；可在控制面手动开机。"));
                return;
            }
            control->loginConnectionPermission = []
            {
                const auto current = aura::LoginStartup::inspect();
                return current.state == aura::LoginStartup::State::registered && current.mode == aura::LoginStartup::Mode::connect;
            };
            if (!control->queueLoginConnection())
                control->loginConnectionUnavailable(juce::String::fromUTF8("此版本未登记为自动接通，本次保持停止。"));
        }
    }
    void closeButtonPressed() override
    {
        if (onWindowClose) onWindowClose();
        else juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }
  private:
    juce::Rectangle<int> minimumOuter(juce::BorderSize<int> frame, juce::Rectangle<int> client) const
    {
        // JUCE constrains the outside rectangle on Windows, including the native frame.
        const auto* cabinet = dynamic_cast<const DesktopCabinet*>(getContentComponent());
        const auto minimum = cabinet && cabinet->smallDesk
            ? frame.addedTo(juce::Rectangle<int>(0, 0, DesktopCabinet::Panel::compactDeskWidth, DesktopCabinet::Panel::compactDeskHeight))
            : juce::Rectangle<int>(0, 0, DesktopCabinet::minimumWidth, DesktopCabinet::minimumHeight);
        const auto outer = frame.addedTo(client);
        return minimum.withSize(juce::jmin(minimum.getWidth(), outer.getWidth()),
                                juce::jmin(minimum.getHeight(), outer.getHeight()));
    }
    // JUCE's desktop peer sends parentSizeChanged when its display list
    // changes. Let Windows finish applying the new DPI and frame first.
    void parentSizeChanged() override
    {
        juce::DocumentWindow::parentSizeChanged();
        if (followDisplays) { displayFitPending = true; triggerAsyncUpdate(); }
    }
    void minimisationStateChanged(bool minimised) override
    {
        juce::DocumentWindow::minimisationStateChanged(minimised);
        if (displayFitPending && !minimised) triggerAsyncUpdate();
    }
    void resized() override
    {
        juce::DocumentWindow::resized();
        if (displayFitPending && !isFullScreen()) triggerAsyncUpdate();
    }
    void handleAsyncUpdate() override
    {
        if (!displayFitPending || !getPeer() || isMinimised() || isFullScreen() || isKioskMode()) return;
        const auto& screens = juce::Desktop::getInstance().getDisplays();
        const auto* nearest = screens.getDisplayForRect(getBounds());
        if (!nearest || nearest->userBounds.isEmpty()) return;
        displayFitPending = false;
        recoverDesktop(screens.getRectangleList(true), nearest->userBounds.toNearestInt());
    }
    bool followDisplays = false, displayFitPending = false;
};
std::unique_ptr<juce::AlertWindow> makeDraftExitPrompt(juce::Component* owner, std::function<void(int)> decision)
{
    auto prompt = std::make_unique<juce::AlertWindow>(juce::String::fromUTF8("退出 YourRack"),
        juce::String::fromUTF8("还有正在编辑的声音草稿。退出将放弃本次尚未保存的修改。\n\n要保留修改，请继续编辑并在机柜中选择「保存并返回」。"),
        juce::MessageBoxIconType::QuestionIcon, owner);
    if (owner) prompt->setLookAndFeel(&owner->getLookAndFeel());
    // Explicit result IDs avoid native/non-native showAsync mappings.
    prompt->addButton(juce::String::fromUTF8("继续编辑"), 0,
        juce::KeyPress(juce::KeyPress::returnKey), juce::KeyPress(juce::KeyPress::escapeKey));
    prompt->addButton(juce::String::fromUTF8("放弃并退出"), 1);
    prompt->enterModalState(true, juce::ModalCallbackFunction::create(std::move(decision)), false);
    return prompt;
}
juce::var draftExitChoiceChecks(const juce::File& evidence)
{
    juce::Array<juce::var> checks; int failed = 0;
    aura::hifi::LookAndFeel look;
    juce::Component owner; owner.setLookAndFeel(&look); owner.setBounds(30, 30, 1040, 720);
    owner.addToDesktop(0); owner.setVisible(true); evidence.createDirectory();
    for (int action = 0; action < 4; ++action)
    {
        int choice = -1;
        auto prompt = makeDraftExitPrompt(&owner, [&](int result) { choice = result; });
        if (action == 0)
        {
            if (auto stream = evidence.getChildFile("quit-draft-confirmation.png").createOutputStream())
                juce::PNGImageFormat().writeImageToStream(prompt->createComponentSnapshot(prompt->getLocalBounds(), true, 1.5f), *stream);
        }
        if (action < 2) prompt->getButton(action)->triggerClick();
        else static_cast<juce::Component*>(prompt.get())->keyPressed(juce::KeyPress(action == 2 ? juce::KeyPress::returnKey : juce::KeyPress::escapeKey));
        const auto deadline = GetTickCount64() + 3000; MSG message {};
        while (choice < 0 && GetTickCount64() < deadline)
        {
            if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            { if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); } }
            else Sleep(1);
        }
        const bool passed = choice == (action == 1 ? 1 : 0);
        auto* row = new juce::DynamicObject();
        row->setProperty("action", juce::StringArray{"continue", "discard", "enter", "escape"}[action]);
        row->setProperty("choice", choice); row->setProperty("passed", passed); checks.add(juce::var(row));
        if (!passed) ++failed;
        prompt->setLookAndFeel(nullptr); prompt.reset();
    }
    owner.setLookAndFeel(nullptr); owner.removeFromDesktop();
    auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("failed", failed);
    result->setProperty("scope", "Actual shared production quit prompt and buttons/Enter/Escape; no full application/OS shutdown or live audio.");
    return juce::var(result);
}
void closeDesktopWindow(MainWindow& window, bool trayAvailable, bool exiting, const std::function<void()>& quit)
{
    if (!exiting && trayAvailable && window.closeToTrayEnabled()) window.setVisible(false);
    else quit();
}
void completeDesktopLaunch(MainWindow& window, bool loginTray, bool trayAvailable)
{
    window.setVisible(!loginTray || !trayAvailable);
}
bool activateExistingDesktop(bool loginTray) noexcept { return !loginTray; }
juce::var desktopActions(const juce::File& directory)
{
    directory.createDirectory(); juce::Array<juce::var> checks; int failed = 0;
    auto check = [&](const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        checks.add(juce::var(item)); failed += !passed;
    };
    juce::Array<juce::var> fits;
    MainWindow desktop(false, false); int quits = 0;
    {
        MainWindow login(false, false, false, false);
        check("login standby window is constructed without initial visibility", !login.isVisible());
        completeDesktopLaunch(login, true, true);
        check("successful login tray keeps stopped window hidden", !login.isVisible() && login.backgroundStatus().isNotEmpty());
        completeDesktopLaunch(login, true, false);
        check("login tray failure shows accessible window", login.isVisible());
        completeDesktopLaunch(login, false, true);
        check("normal startup shows window with a tray", login.isVisible());
        check("duplicate login stays quiet and ordinary launch activates owner", !activateExistingDesktop(true) && activateExistingDesktop(false));
    }
    aura::DesktopTray tray([&] { desktop.setVisible(true); desktop.setMinimised(false); desktop.toFront(true); }, [&] { ++quits; });
    tray.updateTooltip("YourRack / stopped desktop verification");
    auto* view = desktop.systemControl();
    if (view)
    {
        const auto frame = desktop.getPeer()->getFrameSize();
        const auto hit = [&](const char* id)
        {
            auto* button = view->findChildWithID(id);
            if (!button || !button->isShowing()) return false;
            const auto box = desktop.getLocalArea(button, button->getLocalBounds());
            auto* target = desktop.getComponentAt(box.getCentre());
            return desktop.getLocalBounds().contains(box) && (target == button || button->isParentOf(target));
        };
        aura::NativeAuthoringHost slot;
        const bool created = slot.create(*view);
        using Panel = aura::SystemControlView;
        const auto smallest = frame.addedTo(juce::Rectangle<int>(0, 0, Panel::compactDeskWidth, Panel::compactDeskHeight)).expanded(8);
        for (const auto work : {juce::Rectangle<int>(0, 0, 1366, 728), juce::Rectangle<int>(-1280, 40, 1280, 672),
                                juce::Rectangle<int>(0, 0, 960, 492), smallest, juce::Rectangle<int>(-960, 12, 960, 760),
                                juce::Rectangle<int>(0, 0, 1920, 1032)})
        {
            const auto fit = DesktopCabinet::initialBounds(work, frame);
            desktop.fitDesktop(work.withCentre(desktop.getBounds().getCentre()));
            const auto* area = desktop.getContentComponent();
            const double wanted = juce::jmin(1., double(area->getWidth()) / Panel::compactDeskWidth,
                                              double(area->getHeight()) / Panel::compactDeskHeight);
            const auto compactScale = view->getTransform().mat11;
            const auto scaleFits = [&](double required)
            {
                const auto zoom = view->getTransform().mat11;
                return std::abs(zoom - required) < .00001
                    && std::abs(zoom * view->getWidth() - area->getWidth()) < 1.001f
                    && std::abs(zoom * view->getHeight() - area->getHeight()) < 1.001f;
            };
            check("cabinet fits with the native title bar and preserves monitor hit targets at " + work.toString(),
                  work.contains(frame.addedTo(fit)) && desktop.getWidth() == fit.getWidth() && desktop.getHeight() == fit.getHeight()
                  && view->getWidth() >= Panel::compactDeskWidth && view->getHeight() >= Panel::compactDeskHeight
                  && scaleFits(wanted) && hit("listening-face-toggle") && hit("sound-settings-disclosure")
                  && hit("monitor-master-gain") && hit("monitor-master-mute") && hit("monitor-master-number"));
            const auto compactBounds = view->getBounds();
            const auto stationary = desktop.getBounds();
            const auto* gainControl = view->findChildWithID("monitor-master-gain");
            const auto compactGain = gainControl ? desktop.getLocalArea(gainControl, gainControl->getLocalBounds()) : juce::Rectangle<int>{};
            auto* toggle = dynamic_cast<juce::Button*>(view->findChildWithID("listening-face-toggle"));
            const auto changeFace = [&]
            {
                if (toggle && toggle->onClick && toggle->isShowing() && toggle->isEnabled()) toggle->onClick();
            };
            changeFace();
            const auto fullScale = juce::jmin(1., double(area->getWidth()) / Panel::fullDeskWidth,
                                               double(area->getHeight()) / Panel::fullDeskHeight);
            check("full face retains its original working area without moving the window at " + work.toString(),
                view->getWidth() >= Panel::fullDeskWidth && view->getHeight() >= Panel::fullDeskHeight
                && scaleFits(fullScale) && desktop.getBounds() == stationary
                && hit("listening-face-toggle") && hit("monitor-master-gain") && hit("monitor-master-number"));
            changeFace();
            check("return from full restores exact home hit targets at " + work.toString(),
                desktop.getBounds() == stationary && compactScale >= fullScale - .00001 && scaleFits(wanted)
                && compactBounds == view->getBounds() && hit("monitor-master-gain")
                && gainControl && compactGain == desktop.getLocalArea(gainControl, gainControl->getLocalBounds()));
            auto* fitRow = new juce::DynamicObject();
            fitRow->setProperty("work", work.toString());
            fitRow->setProperty("client", area->getLocalBounds().toString());
            fitRow->setProperty("compact", compactBounds.toString());
            fitRow->setProperty("homeScale", compactScale);
            fitRow->setProperty("fullScale", fullScale);
            fitRow->setProperty("gain", compactGain.toString());
            fits.add(juce::var(fitRow));
            // Measure an actual child HWND. Its lower edge must clear the footer.
            const auto bay = view->getLocalBounds().withTrimmedTop(76).withTrimmedBottom(84);
            slot.place(*view, bay);
            const auto handle = reinterpret_cast<HWND>(uintptr_t(slot.editorDescription().hwnd));
            const auto parent = static_cast<HWND>(desktop.getPeer()->getNativeHandle());
            RECT actual{}, client{};
            const bool measured = created && GetWindowRect(handle, &actual) && GetClientRect(parent, &client);
            if (measured) MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&actual), 2);
            const auto scale = double(view->getTransform().mat11) * desktop.getPeer()->getPlatformScaleFactor();
            check("native editor stays within the rack and above the footer at " + work.toString(),
                  measured && actual.left == 0 && std::abs(actual.right - client.right) <= 1
                  && std::abs(actual.top - juce::roundToInt(bay.getY() * scale)) <= 1
                  && std::abs(actual.bottom - juce::roundToInt(bay.getBottom() * scale)) <= 1);
        }
        {
            using Box = juce::Rectangle<int>;
            const Box left(-1600, 0, 1600, 920), right(0, 0, 1366, 728);
            juce::RectangleList<int> two(left); two.add(right);
            const Box span(-468, 94, 1100, 604);
            const auto recovered = [&](Box body, const juce::RectangleList<int>& areas)
            { return DesktopCabinet::recoverBounds(body, frame, areas, right); };
            check("a complete span across adjacent monitors keeps the chosen position", recovered(span, two) == span);
            juce::RectangleList<int> single(right);
            const Box lost(-1540, 72, 1080, 610);
            const auto found = recovered(lost, single);
            check("removing a left-hand screen recovers the title bar and footer at the original size",
                right.contains(frame.addedTo(found)) && found.getWidth() == lost.getWidth()
                && found.getHeight() == lost.getHeight() && recovered(found, single) == found
                && recovered(lost, {}) == lost);
            const Box clipped(18, -30, 985, 610);
            const auto raised = recovered(clipped, single);
            check("a clipped caption moves only as far as necessary", frame.addedTo(raised).getY() == 8
                && raised.getX() == clipped.getX() && raised.getHeight() == clipped.getHeight());
            // Exercise the real Windows peer without changing any monitor.
            const auto area = Box(932, 572).withCentre(desktop.getBounds().getCentre());
            const juce::RectangleList<int> smallScreen(area);
            desktop.recoverDesktop(smallScreen, area);
            const auto shrunk = desktop.getBounds();
            desktop.recoverDesktop(smallScreen, area);
            check("a smaller work area preserves live hit targets and a repeated notification is idempotent",
                area.contains(frame.addedTo(shrunk)) && desktop.getBounds() == shrunk
                && hit("monitor-master-gain") && hit("monitor-master-mute") && hit("monitor-master-number"));
        }
        desktop.fitDesktop(juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()->userBounds.toNearestInt());
    }
    juce::ToggleButton* background = nullptr;
    if (view) for (auto* child : view->getChildren()) if (child->getComponentID() == "closeToTray") background = dynamic_cast<juce::ToggleButton*>(child);
    check("background running is opt-in", background && !desktop.closeToTrayEnabled());
    desktop.onWindowClose = [&] { closeDesktopWindow(desktop, tray.available(), false, [&] { ++quits; }); };
    desktop.closeButtonPressed(); check("default close requests actual shutdown path", quits == 1 && desktop.isVisible());
    if (background) background->setToggleState(true, juce::dontSendNotification);
    desktop.closeButtonPressed();
    check("enabled close uses actual tray registration or exit fallback", tray.available() ? !desktop.isVisible() && quits == 1 : desktop.isVisible() && quits == 2);
    desktop.setVisible(true); desktop.setMinimised(false);
    closeDesktopWindow(desktop, false, false, [&] { ++quits; });
    check("failed registration never hides control window", desktop.isVisible());
    const int before = quits;
    closeDesktopWindow(desktop, true, true, [&] { ++quits; });
    check("exit cleanup bypasses background preference", quits == before + 1 && desktop.isVisible());
    const auto key = "AURA-Desktop-Test-" + juce::Uuid().toString();
    juce::InterProcessLock gate(key); const bool held = gate.enter(0);
    juce::ChildProcess child;
    const bool started = held && child.start({juce::File::getSpecialLocation(juce::File::currentExecutableFile).getFullPathName(), "--desktop-gate-probe", key});
    const bool exited = started && child.waitForProcessToFinish(5000);
    check("separate process cannot acquire held desktop gate", exited && child.getExitCode() == 5);
    if (held) gate.exit();
    juce::ChildProcess next;
    const bool restarted = next.start({juce::File::getSpecialLocation(juce::File::currentExecutableFile).getFullPathName(), "--desktop-gate-probe", key});
    const bool finished = restarted && next.waitForProcessToFinish(5000);
    check("desktop gate becomes available after owner release", finished && next.getExitCode() == 0);
    auto* result = new juce::DynamicObject(); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("displayLayouts", juce::var(fits));
    result->setProperty("trayRegistered", tray.available()); result->setProperty("audioStreamsStarted", false); result->setProperty("cases", juce::var(checks));
    return juce::var(result);
}
juce::var probe(aura::PluginLibrary &library, const juce::File &file)
{
    auto found = library.scan(file);
    juce::Array<juce::var> results;
    int failed = found.isEmpty() ? 1 : 0;
    for (auto &desc : found)
    {
        auto s = library.create(desc, 48000, 256);
        auto *item = new juce::DynamicObject();
        item->setProperty("name", desc.name);
        item->setProperty("format", desc.pluginFormatName);
        item->setProperty("loaded", s->processor != nullptr);
        if (s->processor)
        {
            auto &p = *s->processor;
            const auto layoutRecord = [](juce::AudioProcessor& processor)
            {
                juce::Array<juce::var> inputs, outputs;
                const auto layout = processor.getBusesLayout();
                for (const auto& bus : layout.inputBuses) inputs.add(bus.size());
                for (const auto& bus : layout.outputBuses) outputs.add(bus.size());
                auto* record = new juce::DynamicObject;
                record->setProperty("inputChannels", inputs); record->setProperty("outputChannels", outputs);
                return juce::var(record);
            };
            item->setProperty("layoutBeforePrepare", layoutRecord(p));
            auto *clap = dynamic_cast<aura::ClapPlugin *>(&p);
            p.setRateAndBufferSizeDetails(48000, 256);
            p.prepareToPlay(48000, 256);
            item->setProperty("layoutAfterPrepare", layoutRecord(p));
            juce::AudioBuffer<float> b(2, 256);
            b.clear();
            for (int c = 0; c < 2; ++c)
                juce::FloatVectorOperations::fill(b.getWritePointer(c), 0.2f, 256);
            juce::MidiBuffer midi;
            p.processBlock(b, midi);
            const float initial = b.getSample(0, 0);
            item->setProperty("firstSample", initial);
            item->setProperty("latency", p.getLatencySamples());
            bool good = !clap || !clap->activationFailed();
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < 256; ++i)
                    good &= std::isfinite(b.getSample(c, i));
            p.releaseResources();
            juce::MemoryBlock state;
            p.getStateInformation(state);
            item->setProperty("stateBytes", static_cast<int>(state.getSize()));
            if (clap)
                good &= clap->getLastError().isEmpty();
            auto recreated = library.create(desc, 48000, 256);
            if (!recreated->processor)
            {
                item->setProperty("processed", false);
                ++failed;
                results.add(juce::var(item));
                continue;
            }
            auto &restored = *recreated->processor;
            auto *restoredClap = dynamic_cast<aura::ClapPlugin *>(&restored);
            restored.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
            item->setProperty("layoutAfterStateRestore", layoutRecord(restored));
            if (restoredClap)
                good &= restoredClap->getLastError().isEmpty();
            restored.prepareToPlay(48000, 256);
            item->setProperty("restoredLayoutAfterPrepare", layoutRecord(restored));
            for (int c = 0; c < 2; ++c)
                juce::FloatVectorOperations::fill(b.getWritePointer(c), 0.2f, 256);
            restored.processBlock(b, midi);
            item->setProperty("restoredSample", b.getSample(0, 0));
            item->setProperty("hasEditor", restored.hasEditor());
            if (restoredClap)
                good &= !restoredClap->activationFailed();
            const bool fixture =
                restored.getName() == "Aura Probe" || restored.getName().startsWith("AURA Fixture");
            if (fixture)
                good &= std::abs(initial - 0.1f) < 1e-5f && std::abs(b.getSample(0, 0) - initial) < 1e-5f;
            restored.releaseResources();
            // Exercise the user's "adjust, save, reopen" path without opening
            // an editor or device. Default-state PCM alone cannot prove this.
            juce::Array<juce::var> parameters;
            int editable = -1;
            for (int index = 0; index < p.getParameters().size(); ++index)
            {
                auto* parameter = p.getParameters()[index];
                const auto name = parameter->getName(128);
                auto* entry = new juce::DynamicObject();
                entry->setProperty("index", index); entry->setProperty("name", name);
                entry->setProperty("normalizedValue", parameter->getValue());
                entry->setProperty("automatable", parameter->isAutomatable());
                parameters.add(juce::var(entry));
                if (editable < 0 && parameter->isAutomatable() && !parameter->isBoolean()
                    && parameter != p.getBypassParameter() && !name.containsIgnoreCase("bypass")
                    && parameter->getNumSteps() >= 16)
                    editable = index;
            }
            item->setProperty("parameters", juce::var(parameters));
            item->setProperty("editedStateCheckAvailable", editable >= 0);
            if (editable >= 0)
            {
                auto* parameter = p.getParameters()[editable];
                const auto before = parameter->getValue();
                const auto defaultValue = parameter->getDefaultValue();
                float target = .1f, separation = -1;
                for (const float candidate : {.1f, .5f, .9f})
                {
                    const auto distance = std::min(std::abs(candidate - before), std::abs(candidate - defaultValue));
                    if (distance > separation) { target = candidate; separation = distance; }
                }
                parameter->beginChangeGesture(); parameter->setValueNotifyingHost(target); parameter->endChangeGesture();
                const auto edited = parameter->getValue();
                // Deliver the edit through ordinary processing before saving:
                // VST3 processor state may trail the controller's cached value.
                p.prepareToPlay(48000, 256);
                b.clear(); p.processBlock(b, midi); p.releaseResources();
                juce::MemoryBlock editedState; p.getStateInformation(editedState);
                aura::ProcessGraph editedGraph, reopenedGraph;
                editedGraph.lanes[0]->slots.push_back(std::move(s));
                juce::String sessionError;
                const auto editedSession = editedGraph.session(&sessionError);
                const auto restoreError = sessionError.isEmpty()
                    ? reopenedGraph.loadSession(editedSession, library) : sessionError;
                bool roundtrip = std::isfinite(edited) && std::isfinite(defaultValue)
                    && std::abs(edited - before) >= .1f && std::abs(edited - defaultValue) >= .1f
                    && editedState.getSize() <= 8 * 1024 * 1024 && restoreError.isEmpty()
                    && !reopenedGraph.lanes.empty() && !reopenedGraph.lanes[0]->slots.empty()
                    && reopenedGraph.lanes[0]->slots[0]->processor;
                if (roundtrip)
                {
                    auto& fresh = *reopenedGraph.lanes[0]->slots[0]->processor;
                    roundtrip = editable < fresh.getParameters().size()
                        && fresh.getParameters()[editable]->getName(128) == parameter->getName(128);
                    const auto* originalHosted = dynamic_cast<const juce::HostedAudioProcessorParameter*>(parameter);
                    const auto* restoredHosted = roundtrip ? dynamic_cast<const juce::HostedAudioProcessorParameter*>(fresh.getParameters()[editable]) : nullptr;
                    if (originalHosted)
                        roundtrip &= restoredHosted && originalHosted->getParameterID().isNotEmpty()
                            && originalHosted->getParameterID() == restoredHosted->getParameterID();
                    if (roundtrip)
                    {
                        const auto actual = fresh.getParameters()[editable]->getValue();
                        item->setProperty("reopenedParameterValue", actual);
                        roundtrip = std::isfinite(actual) && std::abs(actual - edited) < 1e-5f;
                    }
                    if (auto* freshClap = dynamic_cast<aura::ClapPlugin*>(&fresh))
                        roundtrip &= freshClap->getLastError().isEmpty();
                }
                item->setProperty("editedParameterIndex", editable);
                item->setProperty("editedParameterName", parameter->getName(128));
                if (const auto* hosted = dynamic_cast<const juce::HostedAudioProcessorParameter*>(parameter))
                    item->setProperty("editedParameterId", hosted->getParameterID());
                item->setProperty("defaultParameterValue", defaultValue);
                item->setProperty("processedEditedBlockBeforeSave", true);
                item->setProperty("originalParameterValue", before);
                item->setProperty("editedParameterValue", edited);
                item->setProperty("editedStateBytes", int(editedState.getSize()));
                item->setProperty("editedParameterStateRoundtrip", roundtrip);
                item->setProperty("editedStateRestoreError", restoreError);
                item->setProperty("editedStateScope", "normal graph session into fresh instance, including LV2 confirmed host values; no physical audio or editor gesture");
                good &= roundtrip;
            }
            item->setProperty("restoreMode", "new instance, matching session load");
            item->setProperty("processed", good);
            if (!good)
                ++failed;
        }
        else
        {
            item->setProperty("error", s->error);
            ++failed;
        }
        results.add(juce::var(item));
    }
    auto *summary = new juce::DynamicObject();
    summary->setProperty("file", file.getFullPathName());
    summary->setProperty("failed", failed);
    summary->setProperty("plugins", juce::var(results));
    return juce::var(summary);
}
class App final : public juce::JUCEApplication, private juce::Timer, private juce::ActionListener
{
  public:
    const juce::String getApplicationName() override
    {
        return "YourRack";
    }
    const juce::String getApplicationVersion() override
    {
        return YOURRACK_VERSION_STRING;
    }
    bool moreThanOneInstanceAllowed() override
    {
        return true;
    }
    void initialise(const juce::String &command) override
    {
        juce::StringArray a;
        a.addTokens(command, true);
        a.trim();
        for (auto &t : a)
            t = t.unquoted();
        if (a.size() > 0 && a[0] == "--export-apo-rack")
        {
            if (a.size() != 4 || !juce::File::isAbsolutePath(a[1]) || !juce::File::isAbsolutePath(a[2])
                || !juce::File::isAbsolutePath(a[3]))
            {
                setApplicationReturnValue(2);
                quit();
                return;
            }
            const juce::File report(a[3]);
            const juce::File destination(a[2]);
            if (report.exists() || report == destination || report.isAChildOf(destination)
                || !report.getParentDirectory().isDirectory())
            {
                setApplicationReturnValue(2);
                quit();
                return;
            }
            const auto result = aura::exportApoRackProfile(juce::File(a[1]), destination);
            auto* output = new juce::DynamicObject();
            output->setProperty("passed", result.wasOk());
            output->setProperty("error", result.getErrorMessage());
            setApplicationReturnValue(report.replaceWithText(juce::JSON::toString(juce::var(output)))
                ? (result.wasOk() ? 0 : 1) : 3);
            quit();
            return;
        }
        // The optional input tool is deliberately independent of the audio desktop.
        const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        if (a.isEmpty() && executable.getFileName().equalsIgnoreCase("YourRack Input Setup.exe"))
        {
            const auto bundle = executable.getParentDirectory();
            const auto manifest = bundle.getChildFile("manifest.json");
            juce::String digest;
            if (manifest.getSize() > 0 && manifest.getSize() <= 1024 * 1024)
                digest = juce::SHA256(manifest).toHexString();
            ingressSetupWindow = aura::createIngressSetupWindow(bundle, digest,
                aura::ingressScriptsSha256, [this] { quit(); }, openWiringFromSetup);
            return;
        }
        if (a.size() == 3 && a[0] == "--ingress-setup")
        {
            ingressSetupWindow = aura::createIngressSetupWindow(juce::File(a[1]), a[2],
                aura::ingressScriptsSha256, [this] { quit(); }, openWiringFromSetup);
            return;
        }
        if (a.size() == 4 && a[0] == "--ingress-setup-ui-test")
        {
            const auto output = juce::File(a[3]);
            const auto result = aura::runIngressSetupUiChecks(juce::File(a[1]), a[2],
                aura::ingressScriptsSha256, output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--usability-feedback-test")
        {
            const auto output = juce::File(a[1]);
            const auto result = aura::SystemControlView::feedbackUsabilityChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--usability-programme-test")
        {
            const auto output = juce::File(a[1]);
            const auto result = aura::SystemControlView::programmeUsabilityChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--usability-settings-test")
        {
            const auto output = juce::File(a[1]);
            const auto result = aura::SystemControlView::settingsUsabilityChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--usability-input-test")
        {
            const auto output = juce::File(a[1]);
            const auto result = aura::SystemControlView::inputUsabilityChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--spectral-paint-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            const auto result = aura::spectralPaintChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--rack-raster-profile")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::RackView::rasterCostProfile(output.getParentDirectory());
            const auto clip = aura::patchClipPaintChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("patchClip",clip);
            result.getDynamicObject()->setProperty("ok",bool(result["ok"]) && int(clip["failed"])==0);
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (bool(result["ok"]) ? 0 : 1) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--effect-panel-layout-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::spectralEditorLayoutChecks(output.getParentDirectory());
            const auto eq = aura::parametricEqEditorLayoutChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("eq", eq);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(eq["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(eq["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--mixer-readability-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::RackView::mixerReadabilityChecks(output.getParentDirectory());
            const auto captions = aura::SystemControlView::inputCaptionStabilityChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("captions", captions);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(captions["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(captions["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--listening-clarity-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::SystemControlView::programmeReadoutChecks(output.getParentDirectory());
            const auto inserts = aura::RackView::insertDisclosureChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("inserts", inserts);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(inserts["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(inserts["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--compressor-layout-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            const auto result = aura::compressorEditorLayoutChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--fixed-terminals-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::fixedTerminalChecks(output.getParentDirectory());
            const auto saved = aura::RackView::fixedTerminalPersistenceChecks(output.getParentDirectory());
            const auto drawer = aura::RackView::drawerNavigationChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("persistence", saved);
            result.getDynamicObject()->setProperty("drawer", drawer);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(saved["count"]) + int(drawer["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(saved["failed"]) + int(drawer["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--drawer-navigation-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            const auto result = aura::RackView::drawerNavigationChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--selection-damage-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            const auto result = aura::selectionDamageChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--draft-ui-state-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::SystemControlView::firstStartGuidanceChecks(output.getParentDirectory());
            const auto nativeHost = aura::nativeEmptyHostChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("nativeHost", nativeHost);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(nativeHost["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(nativeHost["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--stopped-draft-apply-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::runStoppedDraftApplyTests(
                juce::File::getSpecialLocation(juce::File::currentExecutableFile), output.getParentDirectory());
            const auto guidance = aura::SystemControlView::firstStartGuidanceChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("guidance", guidance);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(guidance["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(guidance["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--new-machine-camera-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::RackView::newMachineCameraChecks(output.getParentDirectory());
            const auto guidance = aura::SystemControlView::firstStartGuidanceChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("guidance", guidance);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(guidance["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(guidance["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--direct-editor-workflow-test")
        {
            const auto output = juce::File(a[1]); const auto directory = output.getParentDirectory(); directory.createDirectory();
            auto result = aura::colourEditorLayoutChecks(directory);
            const auto guidance = aura::SystemControlView::firstStartGuidanceChecks(directory);
            const auto insertion = aura::RackView::directInsertWorkflowChecks(directory);
            const auto hierarchy = aura::RackView::nodeControlHierarchyChecks(directory);
            result.getDynamicObject()->setProperty("guidance", guidance);
            result.getDynamicObject()->setProperty("insertion", insertion);
            result.getDynamicObject()->setProperty("hierarchy", hierarchy);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(guidance["count"]) + int(insertion["count"]) + int(hierarchy["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(guidance["failed"]) + int(insertion["failed"]) + int(hierarchy["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--camera-card-cache-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            const auto result = aura::cameraCardCacheChecks(output.getParentDirectory());
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--drawer-editor-layout-test")
        {
            const auto output = juce::File(a[1]); output.getParentDirectory().createDirectory();
            auto result = aura::drawerEditorLayoutChecks(output.getParentDirectory());
            const auto compact = aura::RackView::compactMachineDrawerChecks(output.getParentDirectory());
            result.getDynamicObject()->setProperty("compact", compact);
            result.getDynamicObject()->setProperty("count", int(result["count"]) + int(compact["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(compact["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 3 && a[0] == "--drawer-editor-layout-test"
            && juce::File::isAbsolutePath(a[1]) && juce::File::isAbsolutePath(a[2]))
        {
            const auto output = juce::File(a[1]);
            const auto result = aura::RackView::installedDrawerChecks(juce::File(a[2]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && a[0] == "--workspace-navigation-test")
        {
            const auto output = juce::File(a[1]);
            const auto directory = output.getParentDirectory(); directory.createDirectory();
            auto result = aura::WorkerMixer::cameraNavigationChecks(directory);
            const auto rendering = aura::workspaceDisplayChecks(directory);
            const auto refresh = aura::RackView::authoringRefreshChecks(directory);
            const auto guidance = aura::SystemControlView::firstStartGuidanceChecks(directory);
            result.getDynamicObject()->setProperty("display", rendering);
            result.getDynamicObject()->setProperty("refresh", refresh);
            result.getDynamicObject()->setProperty("guidance", guidance);
            result.getDynamicObject()->setProperty("count", result["cases"].size() + int(rendering["count"]) + int(refresh["count"]) + int(guidance["count"]));
            result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(rendering["failed"]) + int(refresh["failed"]) + int(guidance["failed"]));
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if ((a.size() == 2 || (a.size() == 3 && a[2] == "--worker-only")) && a[0] == "--usability-mixer-test")
        {
            const auto output = juce::File(a[1]);
            auto result = a.size() == 2 ? aura::RackView::mixerUsabilityChecks(output.getParentDirectory()) : juce::var();
            const auto live = aura::WorkerMixer::usabilityChecks(output.getParentDirectory());
            if (auto* combined = result.getDynamicObject())
            {
                combined->setProperty("liveControls", live);
                combined->setProperty("failed", int(result["failed"]) + int(live["failed"]));
            }
            else result = live;
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        if (a.size() == 2 && (a[0] == "--usability-navigation-test" || a[0] == "--usability-draft-test" || a[0] == "--usability-quit-test" || a[0] == "--usability-native-workflow"))
        {
            const auto output = juce::File(a[1]);
            auto result = a[0] == "--usability-navigation-test"
                ? aura::SystemControlView::navigationChecks(output.getParentDirectory())
                : a[0] == "--usability-draft-test" ? aura::RackView::usabilityChecks(output.getParentDirectory())
                : a[0] == "--usability-quit-test" ? draftExitChoiceChecks(output.getParentDirectory())
                : aura::runWorkspaceNativeWorkflow(output.getParentDirectory());
            if (a[0] == "--usability-navigation-test" && result.isObject())
                result.getDynamicObject()->setProperty("failed", result.hasProperty("failures") ? int(result["failures"]) : 1);
            setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
            quit(); return;
        }
        const bool developerDesktop = a.size() == 1 && a[0] == "--developer";
        const bool profileUi = a.size() == 2 && a[0] == "--ui-responsiveness-profile";
        const bool loginConnect = a.size() == 1 && a[0] == aura::LoginStartup::connectArgument;
        const bool loginTray = loginConnect || (a.size() == 1 && a[0] == aura::LoginStartup::argument);
        const bool wiringLaunch = a.size() == 1 && a[0] == wiringLaunchArgument;
        const bool playbackDataLaunch = a.size() > 0 && a[0] == "--playback-data";
        juce::File playbackData;
        if (playbackDataLaunch)
        {
            const auto result = a.size() == 2 ? aura::selectPlaybackDataFolder(a[1], playbackData)
                : juce::Result::fail(juce::String::fromUTF8("请在 --playback-data 后指定一个播放数据文件夹。"));
            if (result.failed())
            {
                MessageBoxW(nullptr, result.getErrorMessage().toWideCharPointer(), L"YourRack", MB_OK | MB_ICONWARNING);
                setApplicationReturnValue(2); quit(); return;
            }
        }
        if (a.size() > 0 && a[0].startsWith("--") && !developerDesktop && !loginTray && !profileUi && !wiringLaunch && !playbackDataLaunch)
        {
            if (a[0] == "--loopback-panel-test" && (a.size() == 2 || a.size() == 3))
            {
                const auto file=juce::File(a[1]); juce::var settings;
                if(a.size()==3) juce::JSON::parse(juce::File(a[2]).loadFileAsString(),settings);
                const auto result=aura::runLoopbackPanelChecks(file.getParentDirectory(),settings);
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"])?1:0):3);
                quit();return;
            }
            if (a[0] == "--digital-loopback")
            {
                std::vector<std::wstring> words{L"YourRack"};
                for (int n = 1; n < a.size(); ++n) words.emplace_back(a[n].toWideCharPointer());
                std::vector<wchar_t*> pointers;
                for (auto& word : words) pointers.push_back(word.data());
                setApplicationReturnValue(aura::measurement::runAsioLoopbackProbe(int(pointers.size()), pointers.data(), aura::measurement::makeSavedRackLoopbackProcessor));
                quit(); return;
            }
            if (a[0] == "--saved-rack-loopback-test" && a.size() == 2)
            {
                const auto result = aura::runSavedRackLoopbackTests();
                setApplicationReturnValue(juce::File(a[1]).replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--background-interruption-shell-check" && a.size() == 2)
            {
                const auto result = aura::DesktopTray::interruptionShellCheck();
                setApplicationReturnValue(juce::File(a[1]).replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--background-interruption-test" && a.size() == 2)
            {
                auto* result = new juce::DynamicObject();
                const auto tray = aura::DesktopTray::interruptionChecks();
                const auto control = aura::SystemControlView::backgroundInterruptionChecks();
                result->setProperty("tray", tray); result->setProperty("control", control);
                result->setProperty("failed", int(tray["failed"]) + int(control["failed"]));
                result->setProperty("audioStreamsStarted", false);
                const juce::var report(result);
                setApplicationReturnValue(juce::File(a[1]).replaceWithText(juce::JSON::toString(report)) ? (int(report["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--login-startup-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runLoginStartupTests(file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--system-playback-probe" && a.size() == 3)
            {
                playbackProbe = std::make_unique<aura::SystemPlaybackProbe>();
                playbackProbe->onComplete = [this](int code) { setApplicationReturnValue(code); quit(); };
                playbackProbe->start(a[1], a[2], juce::File::getSpecialLocation(juce::File::currentExecutableFile));
                return;
            }
            if (a[0] == "--desktop-gate-probe" && a.size() == 2)
            {
                juce::InterProcessLock gate(a[1]); setApplicationReturnValue(gate.enter(0) ? 0 : 5); quit(); return;
            }
            if (a[0] == "--desktop-actions-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); const auto result = desktopActions(file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--power-lifecycle-test" && a.size() == 2)
            {
                const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                window = std::make_unique<MainWindow>(false, false, false, false);
                auto* view = window->systemControl();
                const auto hwnd = static_cast<HWND>(window->getPeer()->getNativeHandle());
                size_t resumeIndex = 0;
                constexpr WPARAM resumeTypes[]{PBT_APMRESUMEAUTOMATIC, PBT_APMRESUMESUSPEND};
                juce::Array<juce::var> ingress;
                auto result = view->powerLifecycleChecks(file.getParentDirectory(), [hwnd, &resumeIndex, &resumeTypes, &ingress](bool suspended)
                {
                    const auto type = suspended ? PBT_APMSUSPEND : resumeTypes[resumeIndex++ % std::size(resumeTypes)];
                    auto* row = new juce::DynamicObject(); ingress.add(juce::var(row));
                    row->setProperty("wParam", int(type));
                    row->setProperty("windowValidBefore", IsWindow(hwnd) != FALSE);
                    const auto delivered = SendMessageW(hwnd, WM_POWERBROADCAST, type, 0);
                    row->setProperty("nativeReturn", juce::String(juce::int64(delivered)));
                    row->setProperty("windowValidAfter", IsWindow(hwnd) != FALSE);
                });
                if (auto* object = result.getDynamicObject()) object->setProperty("nativeIngress", ingress);
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--graph-route-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runGraphRouteIntegrationTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--clap-stepped-check" && a.size() == 3)
            {
                const juce::File file(a[2]); file.getParentDirectory().createDirectory();
                const auto result = aura::runClapSteppedParameterTests(juce::File(a[1]));
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--live-session-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runLiveSessionTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
#if AURA_CONTROL_FORMAT_FIXTURES
            if (a[0] == "--state-capture-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runStateCaptureTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
#endif
            if ((a[0] == "--rate-test" || a[0] == "--high-rate-test") && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runRateIntegrationTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), file.getParentDirectory(), a[0] == "--high-rate-test");
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            int authoringGuardFixtureCode = 0;
            if (aura::tryRunAuthoringUiGuardFixture(a, authoringGuardFixtureCode))
            { setApplicationReturnValue(authoringGuardFixtureCode); quit(); return; }
            if (a[0] == "--headphone-profile-check" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto result = aura::RackView::headphoneProfileChecks(output.getSiblingFile("headphone-profile-cases"));
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--voicing-comparison-check" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto report = aura::runIntuitiveComparisonTests(output.getSiblingFile("editor-cases"));
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(report)) ? (int(report["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--ir-headroom-check" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto dsp = aura::runMatrixIrHeadroomTests();
                const auto editor = aura::runMatrixIrHeadroomEditorTests(output.getSiblingFile("editor-cases"));
                auto* result = new juce::DynamicObject(); juce::var report(result);
                result->setProperty("dsp", dsp); result->setProperty("editor", editor);
                result->setProperty("failed", int(dsp["failed"]) + int(editor["failed"]));
                result->setProperty("audioStreamsStarted", false);
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(report)) ? (int(result->getProperty("failed")) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--listening-profile-check" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto result = aura::RackView::listeningProfileChecks(output.getSiblingFile("listening-profile-cases"));
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--authoring-ui-guard-test" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto result = aura::runAuthoringUiGuardTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), output.getParentDirectory());
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--authoring-embed-test" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto evidence = output.getParentDirectory().getChildFile("embed-" + juce::Uuid().toString());
                const auto result = aura::runAuthoringEmbedTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), evidence);
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--signal-meter-cadence-test" && (a.size() == 2 || a.size() == 3))
            {
                const juce::File output(a[1]);output.getParentDirectory().createDirectory();
                const auto self=juce::File::getSpecialLocation(juce::File::currentExecutableFile);
                const auto worker=a.size()==3?juce::File(a[2]):self;
                const auto result=aura::runSignalMeterCadenceTests(self,output.getParentDirectory(),worker);
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"])?1:0):3);
                quit();return;
            }
            if (a[0] == "--worker-editor-embed-test" && a.size() == 2)
            {
                // Explicit hidden-parent fixture only. No main window,
                // physical audio client, endpoint discovery or imported GUI.
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto evidence = output.getParentDirectory().getChildFile("worker-embed-" + juce::Uuid().toString());
                const auto result = aura::runWorkerEditorEmbedTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), evidence);
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--worker-editor-embed-probe" && a.size() == 3)
            {
                // Explicit installed-effect qualification using the production
                // worker editor path under a hidden parent; no device streams.
                if (!juce::File::isAbsolutePath(a[1]) || !juce::File::isAbsolutePath(a[2]) || !juce::File(a[1]).exists())
                { setApplicationReturnValue(2); quit(); return; }
                const juce::File output(a[2]); output.getParentDirectory().createDirectory();
                const auto evidence = output.getParentDirectory().getChildFile("vendor-embed-" + juce::Uuid().toString());
                const auto result = aura::runWorkerEditorEmbedTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), evidence, juce::File(a[1]));
                setApplicationReturnValue(output.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--session-authoring" && a.size() == 3)
            {
                sessionAuthoring = std::make_unique<aura::SessionAuthoring>();
                sessionAuthoring->start(juce::File(a[1]), juce::File(a[2]), juce::File::getSpecialLocation(juce::File::currentExecutableFile));
                if (sessionAuthoring->terminal()) { setApplicationReturnValue(sessionAuthoring->exitCode()); quit(); }
                else startTimer(25);
                return;
            }
            if (a[0] == "--authoring-undo-test" && a.size() == 2)
            {
                // Isolated components only: no desktop window or audio stream.
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runAuthoringUndoTests();
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--offline-machine-ui-checks" && a.size() == 2 && juce::File::isAbsolutePath(a[1]))
            {
                const auto directory = juce::File(a[1]); directory.createDirectory();
                const auto result = aura::RackView::offlineMachineChecks(directory);
                const auto scene = juce::JSON::parse(juce::File(result["excludedSceneFile"].toString()).loadFileAsString());
                if (scene.isObject())
                {
                    const auto control = aura::SystemControlView::offlineMachineChecks(scene, directory);
                    result.getDynamicObject()->setProperty("controlPlane", control);
                    result.getDynamicObject()->setProperty("count", int(result["count"]) + int(control["count"]));
                    result.getDynamicObject()->setProperty("failed", int(result["failed"]) + int(control["failed"]));
                }
                setApplicationReturnValue(directory.getChildFile("checks.json").replaceWithText(juce::JSON::toString(result))
                    ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--authoring-node-preview")
            {
                // Fresh isolated RackView only; no SessionAuthoring window,
                // device enumeration or playback. An optional explicit session
                // qualifies installed providers without opening their editors.
                if ((a.size() != 2 && a.size() != 3) || !juce::File::isAbsolutePath(a[1])
                    || (a.size() == 3 && !juce::File::isAbsolutePath(a[2])))
                { setApplicationReturnValue(2); quit(); return; }
                const auto directory = juce::File(a[1]); directory.createDirectory();
                const auto result = aura::RackView::authoringNodePreview(directory, a.size() == 3 ? juce::File(a[2]) : juce::File());
                setApplicationReturnValue(directory.getChildFile("checks.json").replaceWithText(juce::JSON::toString(result))
                    ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--branch-connection-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runBranchConnectionTests();
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--session-authoring-test" && a.size() == 2)
            {
                const auto file = juce::File(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runSessionAuthoringTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--development-rack" && a.size() == 1)
            { window = std::make_unique<MainWindow>(true); return; }
            if (a[0] == "--channel-alignment-test" && a.size() == 2)
            {
                const auto result = aura::runChannelAlignmentTests(); const juce::File output(a[1]);
                output.getParentDirectory().createDirectory();
                const bool written = output.replaceWithText(juce::JSON::toString(result));
                setApplicationReturnValue(written ? (int(result["failed"]) ? 1 : 0) : 3); quit(); return;
            }
            else if (a[0] == "--spectral-editor-preview")
            {
                int code = 2;
                if (a.size() == 2 || (a.size() == 3 && a[2] == "processed"))
                {
                    // Offscreen editor only. The optional curve comes from actual
                    // local DSP processing, not a fabricated display or device stream.
                    auto effect = std::make_unique<aura::SpectralProcessor>();
                    if (a.size() == 3)
                    {
                        effect->prepareToPlay(48000, 256);
                        juce::AudioBuffer<float> block(2, 256);
                        juce::MidiBuffer midi;
                        for (int n = 0; n < 192; ++n)
                        {
                            for (int i = 0; i < 256; ++i)
                            {
                                const auto t = double(n * 256 + i) / 48000;
                                const auto v = float(.12 * std::sin(juce::MathConstants<double>::twoPi * 997 * t)
                                    + .04 * std::sin(juce::MathConstants<double>::twoPi * 6000 * t));
                                for (int ch = 0; ch < 2; ++ch) block.setSample(ch, i, v);
                            }
                            effect->processBlock(block, midi);
                        }
                    }
                    {
                        aura::BuiltinEditor editor(*effect);
                        code = editor.screenshot(juce::File(a[1])).isEmpty() ? 0 : 1;
                    }
                    if (a.size() == 3) effect->releaseResources();
                }
                setApplicationReturnValue(code); quit(); return;
            }
            else if (a[0] == "--spectrum-test" && a.size() == 2)
            {
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                const auto result = aura::runSpectrumTests(output.getParentDirectory().getChildFile("screens"));
                const bool written = output.replaceWithText(juce::JSON::toString(result));
                setApplicationReturnValue(written && int(result["failed"]) == 0 ? 0 : 1); quit(); return;
            }
            else if ((a[0] == "--builtin-editor-test" || a[0] == "--channel-alignment-profile-test") && a.size() == 2)
            {
                const juce::File output(a[1]);
                const bool channelAlignment = a[0] == "--channel-alignment-profile-test";
                // The editor suite creates native controls on the message
                // thread. Run after initialise() releases its large CLI frame.
                juce::MessageManager::callAsync([this, output, channelAlignment]
                {
                    const auto evidence = output.getParentDirectory().getChildFile("builtin-editor-cases");
                    const auto result = channelAlignment ? aura::runChannelAlignmentProfileChecks(evidence)
                                                         : aura::runBuiltinEditorTests(evidence);
                    const bool written = output.replaceWithText(juce::JSON::toString(result));
                    setApplicationReturnValue(written ? (int(result["failed"]) ? 1 : 0) : 3);
                    quit();
                });
                return;
            }
#if defined(AURA_CLAP_GUI_FIXTURE_PATH)
            if (a[0] == "--clap-gui-test" && a.size() == 2)
            {
                const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::runClapGuiTests(file.getParentDirectory());
                const bool written = file.replaceWithText(juce::JSON::toString(result));
                setApplicationReturnValue(written && int(result["failed"]) == 0 ? 0 : 1); quit(); return;
            }
#endif
            if (a[0] == "--export-factory-presets")
            {
                int code = 2;
                if (a.size() == 2)
                {
                    const juce::File directory(a[1]);
                    // Export only to a new directory, preserving all existing user sessions.
                    if (!directory.exists() && directory.createDirectory().wasOk())
                    {
                        code = 0;
                        for (const auto& preset : aura::factoryPresets())
                        {
                            juce::String error;
                            const auto session = aura::makeFactoryPreset(preset.id, error);
                            if (error.isNotEmpty() || !session.isObject()
                                || !directory.getChildFile(juce::String(preset.id) + ".aura")
                                    .replaceWithText(juce::JSON::toString(session))) code = 1;
                        }
                    }
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--session-tone-probe")
            {
                int code = 2;
                if (a.size() == 4)
                {
                    const auto report = sessionToneProbe(juce::File(a[1]), a[2].getDoubleValue());
                    const juce::File output(a[3]); output.getParentDirectory().createDirectory();
                    code = !output.exists() && output.replaceWithText(juce::JSON::toString(report)) && bool(report["passed"]) ? 0 : 1;
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--preset-menu-preview")
            {
                int code = 2;
                if (a.size() == 2 || (a.size() == 3 && a[2] == "small"))
                    code = aura::presetChoicePreview(juce::File(a[1]), a.size() == 3 ? 360 : 470) ? 0 : 1;
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--authoring-layout-preview")
            {
                int code = 2;
                if (a.size() == 2 || (a.size() == 3 && a[2] == "small"))
                {
                    // Isolated editor, no preferences or desktop window, no audio.
                    aura::RackView view(true, false);
                    view.setSize(a.size() == 3 ? 1100 : 1440, a.size() == 3 ? 740 : 940);
                    code = view.screenshot(juce::File(a[1])).isEmpty() ? 0 : 1;
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--daily-buffer-check")
            {
                const auto result = aura::SystemControlView::dailyBufferChecks(a.size() == 2 ? juce::File(a[1]).getParentDirectory() : juce::File());
                const bool saved = a.size() == 2 && juce::File(a[1]).replaceWithText(juce::JSON::toString(result));
                setApplicationReturnValue(saved && int(result["failed"]) == 0 ? 0 : 1); quit(); return;
            }
            if (a[0] == "--prepared-topology-probe")
            {
                if (a.size() != 2 || !juce::File::isAbsolutePath(a[1]))
                { setApplicationReturnValue(2); quit(); return; }
                const juce::File directory(a[1]);
                if (directory.exists() || directory.createDirectory().failed())
                { setApplicationReturnValue(2); quit(); return; }
                const auto report = aura::runPreparedTopologyProbe(juce::File::getSpecialLocation(juce::File::currentExecutableFile), directory);
                const bool saved = directory.getChildFile("checks.json").replaceWithText(juce::JSON::toString(report));
                setApplicationReturnValue(saved && int(report["failures"]) == 0 ? 0 : 1); quit(); return;
            }
            if (a[0] == "--routing-editor-check")
            {
                // Headless UI command dispatch only: no worker, plugin window or audio stream.
                int failed = 0, checked = 0;
                auto check = [&](bool ok) { ++checked; if (!ok) ++failed; };
                std::vector<aura::control::Command> sent;
                aura::WorkerMixer mixer([&](aura::control::Command c) { sent.push_back(c); return true; });
                int editRequests = 0; mixer.onEditRouting = [&](aura::WorkerMixer::DraftAction, const juce::String&) { ++editRequests; };
                std::function<juce::Button*(juce::Component&, const juce::String&)> find;
                find = [&](juce::Component& parent, const juce::String& id) -> juce::Button*
                {
                    if (parent.getComponentID() == id) return dynamic_cast<juce::Button*>(&parent);
                    for (int i = 0; i < parent.getNumChildComponents(); ++i)
                        if (auto* found = find(*parent.getChildComponent(i), id)) return found;
                    return nullptr;
                };
                aura::control::Snapshot state{}; state.revision = 1; state.laneCount = 2;
                for (uint32_t lane : {0u, 1u, aura::control::masterLane})
                {
                    auto& row = state.lanes[lane]; juce::String("Example").copyToUTF8(row.name, aura::control::nameBytes);
                    row.slotCount = 1; juce::String("Effect").copyToUTF8(row.slots[0].name, aura::control::nameBytes);
                    row.slots[0].flags = lane == 1 ? 0 : 2;
                }
                mixer.update(state, true, 0, {});
                auto* button = find(mixer, "lane-0-editor-0");
                auto* masterButton = find(mixer, "lane-8-editor-0");
                auto* unsupported = find(mixer, "lane-1-editor-0");
                auto* editRouting = find(mixer, "cabinet-edit-routing");
                if (editRouting) editRouting->onClick();
                check(editRouting && editRouting->isEnabled() && editRequests == 1);
                check(button && button->isEnabled() && button->getWantsKeyboardFocus());
                check(unsupported && !unsupported->isEnabled());
                if (button) button->onClick();
                check(sent.size() == 1 && sent.back().op == aura::control::Op::editor && sent.back().lane == 0 && sent.back().slot == 0 && sent.back().value == 1);
                state.lanes[0].slots[0].flags = 6; ++state.revision; mixer.update(state, true, 0, {});
                if (button) button->onClick();
                check(sent.size() == 2 && sent.back().value == 0 && button->getToggleState());
                mixer.update({}, false, 0, {}); if (button) button->onClick();
                check(button && !button->isEnabled() && sent.size() == 2);
                if (editRouting) editRouting->onClick();
                check(editRouting && !editRouting->isEnabled() && editRequests == 1);
                state.laneCount = 1; state.lanes[1] = {}; ++state.revision; mixer.update(state, true, 0, {});
                check(find(mixer, "lane-8-editor-0") == masterButton);
                if (masterButton) masterButton->onClick();
                check(sent.size() == 3 && sent.back().lane == aura::control::masterLane && sent.back().value == 1);
                state.lanes[0].slotCount = 0; ++state.revision; mixer.update(state, true, 0, {});
                if (button) button->onClick();
                check(button && !button->isVisible() && !button->isEnabled() && sent.size() == 3);
                if (unsupported) unsupported->onClick(); check(sent.size() == 3);
                state.laneCount = aura::control::maxLanes; ++state.revision;
                for (auto& row : state.lanes)
                {
                    juce::String("Dense").copyToUTF8(row.name, aura::control::nameBytes); row.slotCount = aura::control::maxSlots;
                    for (auto& plugin : row.slots) { juce::String("Effect").copyToUTF8(plugin.name, aura::control::nameBytes); plugin.flags = 2; }
                }
                mixer.update(state, true, 0, {});
                auto* finalSlot = find(mixer, "lane-7-editor-7");
                check(finalSlot && finalSlot->isVisible() && finalSlot->isEnabled() && find(mixer, "lane-8-editor-0") == masterButton);
                if (finalSlot) finalSlot->onClick();
                check(sent.size() == 4 && sent.back().lane == 7 && sent.back().slot == 7);
                state.flags = 0xffffffffu; mixer.update(state, true, 0, {});
                if (finalSlot) finalSlot->onClick(); check(sent.size() == 4 && !finalSlot->isEnabled());
                auto* report = new juce::DynamicObject(); report->setProperty("checks", checked); report->setProperty("failures", failed);
                report->setProperty("audioOrPluginWindowsStarted", false);
                const juce::var result(report);
                const bool saved = a.size() == 2 && juce::File(a[1]).replaceWithText(juce::JSON::toString(result));
                setApplicationReturnValue(failed == 0 && saved ? 0 : 1); quit(); return;
            }
            if (a[0] == "--mixer-layout-preview")
            {
                int code = 2;
                const auto cases = juce::StringArray{"empty", "parallel", "reference", "stale", "dense", "mixing", "mixing-stale", "mixing-dense", "mixing-reference", "editors"};
                if ((a.size() == 3 || (a.size() == 4 && a[3] == "small")) && cases.contains(a[2]))
                {
                    // Illustrative topology only; never start a worker or send commands.
                    aura::WorkerMixer mixer([](aura::control::Command) { return false; });
                    const bool dense = a[2] == "dense" || a[2] == "mixing-dense";
                    const bool reference = a[2] == "reference" || a[2] == "mixing-reference";
                    const bool stale = a[2] == "stale" || a[2] == "mixing-stale";
                    if (a.size() == 4) mixer.setSize(1040, 720);
                    aura::control::Snapshot state{};
                    if (a[2] != "empty")
                    {
                        state.revision = 1; state.laneCount = dense ? 8 : 2;
                        state.flags = reference ? 5 : 1;
                        for (uint32_t lane = 0; lane < state.laneCount; ++lane)
                        {
                            auto& branch = state.lanes[lane];
                            (juce::String::fromUTF8("示例支路 ") + juce::String(lane + 1)).copyToUTF8(branch.name, aura::control::nameBytes);
                            branch.gainDb = -6; branch.slotCount = dense ? 8 : lane == 0 ? 3 : 1;
                            for (uint32_t slot = 0; slot < branch.slotCount; ++slot)
                            {
                                auto& effect = branch.slots[slot];
                                (juce::String::fromUTF8(slot == 0 ? "染色 · 示例" : slot == 1 ? "频谱抑制 · 示例" : "空间 · 示例")
                                    + " " + juce::String(slot + 1)).copyToUTF8(effect.name, aura::control::nameBytes);
                                effect.flags = a[2].startsWith("editors") ? 2u : slot == 1 && lane == 1 ? 1u : 0u;
                            }
                        }
                        auto& master = state.lanes[aura::control::masterLane];
                        juce::String("MASTER").copyToUTF8(master.name, aura::control::nameBytes);
                        master.gainDb = -12; master.slotCount = 1;
                        juce::String::fromUTF8("主处理 · 示例").copyToUTF8(master.slots[0].name, aura::control::nameBytes);
                        if (a[2].startsWith("editors")) master.slots[0].flags = 6;
                        mixer.update(state, true, 0, juce::String::fromUTF8("布局示例 · 未连接处理器或启动音频"));
                        if (stale) mixer.update({}, false, 0, juce::String::fromUTF8("布局示例 · 断开后保留上次布局，非当前声路"));
                    }
                    if (a[2].startsWith("mixing")) mixer.showRoutingMap(false);
                    const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                    code = mixer.screenshot(output).isEmpty() ? 0 : 1;
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--master-dial-preview")
            {
                int code = 2;
                const auto values = juce::StringArray{"-60", "-30", "-12", "0", "18"};
                const bool disabled = a.size() == 4 && a[3] == "disabled";
                const bool compact = a.size() == 4 && a[3] == "compact";
                if ((a.size() == 3 || (a.size() == 4 && (disabled || compact))) && values.contains(a[2]))
                {
                    // Isolated rendering sample; no control bridge, settings, audio or desktop peer.
                    aura::hifi::LookAndFeel theme;
                    juce::Slider dial;
                    dial.setComponentID("monitor-master-gain");
                    dial.setLookAndFeel(&theme);
                    dial.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
                    dial.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f,
                        juce::MathConstants<float>::pi * 2.75f, true);
                    dial.setRange(-60, 18, .01);
                    dial.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
                    dial.setValue(a[2].getDoubleValue(), juce::dontSendNotification);
                    dial.setEnabled(!disabled);
                    dial.setSize(compact ? 202 : 236, compact ? 202 : 236);
                    dial.setVisible(true);
                    auto picture = juce::Image(juce::Image::ARGB, dial.getWidth(), dial.getHeight(), true);
                    {
                        juce::Graphics canvas(picture); canvas.fillAll(aura::hifi::base);
                        canvas.drawImageAt(dial.createComponentSnapshot(dial.getLocalBounds()), 0, 0);
                    }
                    const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                    auto stream = file.createOutputStream(); juce::PNGImageFormat png;
                    code = stream && stream->setPosition(0) && stream->truncate().wasOk()
                        && png.writeImageToStream(picture, *stream) ? 0 : 1;
                    dial.setLookAndFeel(nullptr);
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--signal-inspector-preview")
            {
                // Saved readings only: no queries, audio, desktop window or ownership.
                int code = 2;
                if (a.size() == 3)
                {
                    const auto source = juce::File::getCurrentWorkingDirectory().getChildFile(a[1]);
                    const auto target = juce::File::getCurrentWorkingDirectory().getChildFile(a[2]);
                    if (source.existsAsFile() && source.getSize() <= 1024 * 1024 && !target.exists())
                    {
                        const auto saved = juce::JSON::parse(source.loadFileAsString());
                        if (saved.isObject())
                        {
                            aura::SignalInspector view; view.setSize(860, 714);
                            view.update(saved, juce::String::fromUTF8("已结束路线 · 保存读数"), false, false);
                            code = view.screenshot(target).isEmpty() ? 0 : 1;
                        }
                    }
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--connection-guide-preview")
            {
                int code = 2;
                const bool details = a.size() >= 4 && (a[3] == "details" || a[3] == "system-details");
                const bool system = a.size() >= 4 && (a[3] == "system" || a[3] == "system-details");
                const auto state = a.size() == 5 ? a[4] : a.size() == 4 && !details && !system ? a[3] : juce::String();
                const bool validState = state.isEmpty() || state == "stale" || state == "error";
                if ((a.size() == 3 || (a.size() == 4 && (details || system || state.isNotEmpty()))
                    || (a.size() == 5 && (details || system) && state.isNotEmpty())) && validState
                    && (a[2] == "empty" || a[2] == "capture" || a[2] == "loopback"))
                {
                    // Layout examples only: no endpoint queries, desktop window or audio streams.
                    aura::ConnectionGuide guide({}, {});
                    guide.showConnectionDetails(details);
                    guide.showSystemInstructions(system);
                    aura::RenderEndpoint input, target;
                    aura::InputOptions inputFormat;
                    aura::OutputOptions outputFormat;
                    if (a[2] != "empty")
                    {
                        input = {L"layout-input-example", a[2] == "capture" ? L"CABLE Output (VB-Audio Virtual Cable)"
                            : L"CABLE Input (VB-Audio Virtual Cable)", a[2] == "capture"
                            ? aura::EndpointFlow::capture : aura::EndpointFlow::render};
                        target = {L"layout-output-example", L"Example DAC / Headphone Output", aura::EndpointFlow::render};
                        inputFormat.supported = inputFormat.floatingPoint = true;
                        inputFormat.sampleRate = 48000; inputFormat.channels = 2;
                        inputFormat.containerBits = inputFormat.validBits = 32;
                        outputFormat.supported = outputFormat.exclusive = true;
                        outputFormat.sampleRate = 48000; outputFormat.containerBits = 32;
                        outputFormat.validBits = 24; outputFormat.periods = {512};
                    }
                    if (state == "error")
                    { inputFormat.supported = outputFormat.supported = false; inputFormat.error = int32_t(0x88890008u); }
                    guide.update(input, target, inputFormat, outputFormat, a[2] == "empty" ? 0 : 48000,
                        a[2] == "empty" ? 0 : 512, 2, state == "stale",
                        juce::String::fromUTF8("布局示例 · 未查询设备或启动音频"));
                    code = guide.screenshot(juce::File(a[1])).isEmpty() ? 0 : 1;
                }
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--control-screenshot")
            {
                int code = 2;
                const bool hasSize = a.size() == 4 || a.size() == 5 || a.size() == 6;
                const bool validSize = hasSize && a[2].containsOnly("0123456789")
                    && a[3].containsOnly("0123456789") && a[2].getIntValue() >= 1040
                    && a[2].getIntValue() <= 3840 && a[3].getIntValue() >= 720
                    && a[3].getIntValue() <= 2160;
                if (a.size() == 2 || (validSize && (a.size() == 4 || (a[4] == "advanced" && (a.size() == 5 || a[5] == "developer")))))
                {
                    aura::SystemControlView control(false, a.size() == 6);
                    if (a.size() < 5) control.setListeningFace(aura::SystemControlView::ListeningFace::compact);
                    if (hasSize) control.setSize(a[2].getIntValue(), a[3].getIntValue());
                    if (a.size() >= 5) control.showSoundSettings(true);
                    code = control.screenshot(juce::File(a[1])).isEmpty() ? 0 : 1;
                }
                // Invalid screenshot arguments also exit before constructing a desktop window.
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--embedded-mixer-check")
            {
                if (a.size() != 2 || !juce::File::isAbsolutePath(a[1]))
                { setApplicationReturnValue(2); quit(); return; }
                const auto directory = juce::File(a[1]); directory.createDirectory();
                const auto result = aura::SystemControlView::embeddedMixerChecks(directory);
                setApplicationReturnValue(directory.getChildFile("checks.json").replaceWithText(juce::JSON::toString(result))
                    ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if ((a[0] == "--global-mute-check" || a[0] == "--global-mute-input-desktop-check") && (a.size() == 2 || a.size() == 3))
            {
                const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                if (a.size() == 3 && a[2] != "ctrl-alt-shift-m") { setApplicationReturnValue(2); quit(); return; }
                const auto chord = a.size() == 3 ? aura::GlobalMuteHotkey::Chord::controlAltShiftM : aura::GlobalMuteHotkey::Chord::controlAltM;
                const auto native = aura::runGlobalMuteHotkeyTests(a[0] == "--global-mute-input-desktop-check", chord);
                const auto controls = aura::SystemControlView::globalMuteChecks(file.getParentDirectory());
                auto* report = new juce::DynamicObject(); report->setProperty("native", native); report->setProperty("controls", controls);
                const int failures = int(native["failed"]) + (controls.isObject() ? int(controls["failed"]) : 1);
                report->setProperty("failed", failures); report->setProperty("audioStreamsStarted", false);
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(juce::var(report))) ? (failures ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--installed-ingress-ui-check" && a.size() == 2)
            {
                if (!juce::File::isAbsolutePath(a[1])) { setApplicationReturnValue(2); quit(); return; }
                const juce::File directory(a[1]);
                if (directory.exists() || directory.createDirectory().failed()) { setApplicationReturnValue(3); quit(); return; }
                const auto result = aura::runInstalledIngressUiChecks(directory);
                setApplicationReturnValue(directory.getChildFile("checks.json").replaceWithText(juce::JSON::toString(result))
                    ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--listening-setup-drop-check" && a.size() == 3)
            {
                const juce::File profile(a[1]), directory(a[2]);
                if (!juce::File::isAbsolutePath(a[1]) || !juce::File::isAbsolutePath(a[2])
                    || !profile.existsAsFile() || !profile.hasFileExtension("aura-setup") || directory.exists())
                { setApplicationReturnValue(2); quit(); return; }
                if (directory.createDirectory().failed())
                { setApplicationReturnValue(3); quit(); return; }
                const auto result = aura::runListeningSetupDropChecks(profile, directory);
                setApplicationReturnValue(directory.getChildFile("checks.json").replaceWithText(juce::JSON::toString(result))
                    ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--control-ui-test" && a.size() == 2)
            {
                // This diagnostic calls a large fixture suite. Keep the
                // control object off the already substantial startup stack.
                auto control = std::make_unique<aura::SystemControlView>(false);
                const juce::File output(a[1]); output.getParentDirectory().createDirectory();
                int code = 0;
                const auto result = control->uiTests(output.getParentDirectory());
                code = int(result["failed"]) > 0 ? 1 : 0;
                if (!output.replaceWithText(juce::JSON::toString(result))) code = 3;
                setApplicationReturnValue(code); quit(); return;
            }
            if (a[0] == "--reference-match-controls-check" && a.size() == 2)
            {
                const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::SystemControlView::referenceMatchControlsChecks(file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--developer-controls-check" && a.size() == 2)
            {
                const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                const auto result = aura::SystemControlView::developerControlsChecks();
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(result)) ? (int(result["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--input-test-signal")
            {
                setApplicationReturnValue(aura::runInputTestSignal(a)); quit(); return;
            }
            if (a[0] == "--output-switch-integration")
            {
                if (a.size() != 3 || juce::File(a[2]).exists()) { setApplicationReturnValue(2); quit(); return; }
                const juce::File settings(a[1]), evidence(a[2]);
                juce::MessageManager::callAsync([this, settings, evidence]
                {
                    const auto report = aura::SystemControlView::outputSwitchIntegration(settings, evidence);
                    setApplicationReturnValue(evidence.getChildFile("verification.json").replaceWithText(juce::JSON::toString(report))
                        ? (bool(report["passed"]) ? 0 : 1) : 3);
                    quit();
                });
                return;
            }
            if (a[0] == "--input-test-controls-check" || a[0] == "--appearance-check" || a[0] == "--output-switch-checks")
            {
                if (a[0] == "--appearance-check" && a.size() == 3 && a[2] == "--state-only")
                {
                    auto* state = new juce::DynamicObject();
                    state->setProperty("skin", aura::hifi::skinToken(aura::hifi::currentSkin()));
                    state->setProperty("environment", juce::SystemStats::getEnvironmentVariable("AURA_INTERFACE_SKIN", {}));
                    setApplicationReturnValue(juce::File(a[1]).replaceWithText(juce::JSON::toString(juce::var(state))) ? 0 : 3);
                    quit(); return;
                }
                if (a.size() != 2) { setApplicationReturnValue(2); quit(); return; }
                const juce::File file(a[1]); file.getParentDirectory().createDirectory();
                const auto report = a[0] == "--output-switch-checks" ? aura::SystemControlView::outputSwitchChecks(file.getParentDirectory()) : a[0] == "--appearance-check"
                    ? aura::SystemControlView::appearanceChecks(file.getParentDirectory())
                    : aura::SystemControlView::inputTestControlsChecks(file.getParentDirectory());
                setApplicationReturnValue(file.replaceWithText(juce::JSON::toString(report)) ? (int(report["failed"]) ? 1 : 0) : 3);
                quit(); return;
            }
            if (a[0] == "--input-test-integration")
            {
                if (a.size() != 3 || juce::File(a[2]).exists()) { setApplicationReturnValue(2); quit(); return; }
                const juce::File settings(a[1]), evidence(a[2]);
                // JUCE withholds Windows UIA providers during initialise().
                // Run the native workflow after normal startup completes.
                juce::MessageManager::callAsync([this, settings, evidence]
                {
                    const auto report = aura::SystemControlView::inputTestIntegrationChecks(settings, evidence);
                    setApplicationReturnValue(evidence.getChildFile("verification.json").replaceWithText(juce::JSON::toString(report))
                        ? (bool(report["passed"]) ? 0 : 1) : 3);
                    quit();
                });
                return;
            }
            if (a[0] == "--default-output-guardian" && a.size() == 3)
            {
                setApplicationReturnValue(aura::runDefaultOutputGuardian(juce::File(a[1]), juce::File(a[2])));
                quit(); return;
            }
            if (a[0] == "--system-default-ui-test" && a.size() == 3)
            {
                const auto evidence = juce::File(a[2]);
                const auto report = aura::SystemControlView::defaultOutputIntegrationChecks(juce::File(a[1]), evidence);
                evidence.getChildFile("verification.json").replaceWithText(juce::JSON::toString(report, true));
                setApplicationReturnValue(bool(report["passed"]) ? 0 : 1); quit(); return;
            }
            if ((a[0] == "--default-output-recovery" || a[0] == "--default-output-owned-recovery")
                && (a.size() == 3 || (a.size() == 4 && a[3] == "--confirm-direct-output")))
            {
                setApplicationReturnValue(aura::runDefaultOutputRecovery(juce::File(a[1]), juce::File(a[2]),
                    a[0] == "--default-output-owned-recovery" ? aura::DefaultRecoveryOrigin::currentDesktop : aura::DefaultRecoveryOrigin::orphan,
                    a.size() == 4));
                quit(); return;
            }
            if (a[0] == "--default-output-recovery-authority-test" && (a.size() == 2 || a.size() == 4))
            {
                setApplicationReturnValue(aura::runDefaultRecoveryAuthorityChecks(juce::File(a[1]),
                    a.size() == 4 ? DWORD(a[2].getLargeIntValue()) : 0,
                    a.size() == 4 ? uint64_t(a[3].getLargeIntValue()) : 0));
                quit(); return;
            }
            if (a[0] == "--default-output-recovery-ui-test" && a.size() == 2)
            {
                const auto evidence = juce::File(a[1]);
                const auto report = aura::SystemControlView::defaultOutputRecoveryChecks(evidence);
                evidence.getChildFile("verification.json").replaceWithText(juce::JSON::toString(report, true));
                setApplicationReturnValue(bool(report["passed"]) ? 0 : 1); quit(); return;
            }
            if (a[0] == "--default-output-recovery-scan" && a.size() == 2)
            {
                const auto evidence = juce::File(a[1]);
                const auto report = aura::SystemControlView::defaultOutputRecoveryChecks(evidence, false);
                evidence.getChildFile("verification.json").replaceWithText(juce::JSON::toString(report, true));
                setApplicationReturnValue(bool(report["passed"]) ? 0 : 1); quit(); return;
            }
            if (a[0] == "--asio-input-controls-test" && a.size() == 2)
            {
                const auto report = aura::SystemControlView::asioInputControlsChecks(juce::File(a[1]).getParentDirectory());
                const bool saved = juce::File(a[1]).replaceWithText(juce::JSON::toString(report, true));
                setApplicationReturnValue(saved ? (bool(report["passed"]) ? 0 : 1) : 3); quit(); return;
            }
            if (a[0] == "--asio-controls-test" && a.size() == 2)
            {
                const auto report = aura::SystemControlView::asioControlsChecks(juce::File(a[1]).getParentDirectory());
                const bool saved = juce::File(a[1]).replaceWithText(juce::JSON::toString(report, true));
                setApplicationReturnValue(saved ? (bool(report["passed"]) ? 0 : 1) : 3); quit(); return;
            }
            if ((a[0] == "--list-asio-drivers" && a.size() == 2) || (a[0] == "--probe-asio-driver" && a.size() == 3))
            {
                auto* result = new juce::DynamicObject(); juce::var report(result);
                std::string error;
                const bool probing = a[0] == "--probe-asio-driver";
                result->setProperty("scope", probing ? "Explicit selected ASIO driver initialization and capability query; no stream or sample-rate change."
                    : "Windows ASIO registry enumeration only; no driver loaded or stream started.");
                bool passed = true;
                if (!probing)
                {
                    juce::Array<juce::var> entries;
                    for (const auto& driver : aura::AsioOutput::enumerate(error))
                    {
                        auto* entry = new juce::DynamicObject(); entry->setProperty("id", juce::String(driver.id.c_str()));
                        entry->setProperty("name", juce::String(driver.name.c_str())); entries.add(juce::var(entry));
                    }
                    result->setProperty("drivers", entries); passed = error.empty();
                }
                else
                {
                    aura::AsioOutputInfo info;
                    passed = aura::AsioOutput::probe(a[1].toWideCharPointer(), info, error);
                    result->setProperty("driverId", a[1]); result->setProperty("driverName", juce::String::fromUTF8(info.driverName.c_str()));
                    result->setProperty("currentRate", info.currentRate);
                    result->setProperty("minFrames", int(info.minFrames)); result->setProperty("maxFrames", int(info.maxFrames));
                    result->setProperty("preferredFrames", int(info.preferredFrames)); result->setProperty("granularity", int(info.granularity));
                    result->setProperty("outputLatencyKnown", info.outputLatencyKnown);
                    if (info.outputLatencyKnown) result->setProperty("outputLatencyFrames", int(info.outputLatencyFrames));
                    juce::Array<juce::var> rates, channels;
                    for (const auto hz : info.supportedRates) rates.add(int(hz));
                    for (const auto& channel : info.channels)
                    {
                        auto* entry = new juce::DynamicObject(); entry->setProperty("index", int(channel.index));
                        entry->setProperty("name", juce::String::fromUTF8(channel.name.c_str()));
                        entry->setProperty("containerBits", int(channel.containerBits)); entry->setProperty("validBits", int(channel.validBits));
                        entry->setProperty("floating", channel.floating); channels.add(juce::var(entry));
                    }
                    result->setProperty("supportedRates", rates); result->setProperty("channels", channels);
                }
                result->setProperty("error", juce::String::fromUTF8(error.c_str())); result->setProperty("passed", passed);
                const bool saved = juce::File(a[probing ? 2 : 1]).replaceWithText(juce::JSON::toString(report, true));
                setApplicationReturnValue(saved ? (passed ? 0 : 1) : 3); quit(); return;
            }
            const bool recordRouteTiming = a.size() == 4 && a[3] == "--record-transport-timing";
            const bool preparedCutover = a.size() == 5 && a[3] == "--defer-streams" && a[4].isNotEmpty();
            if (a[0] == "--system-route" && (a.size() == 3 || recordRouteTiming || preparedCutover))
            {
                // This route and its future workers only; never alter the
                // desktop/global environment or enable inherited PCM capture.
                if (recordRouteTiming && (!SetEnvironmentVariableW(L"AURA_WORKER_TIMING", L"1")
                    || !SetEnvironmentVariableW(L"AURA_CAPTURE_RECOVERY_PCM", L"0")
                    || !SetEnvironmentVariableW(L"AURA_WORKER_PCM_TRACE_SECONDS", L"")))
                { setApplicationReturnValue(2); quit(); return; }
                systemRoute = std::make_unique<aura::SystemRoute>();
                const auto self = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
                systemRoute->start(juce::File(a[1]), juce::File(a[2]), self, preparedCutover ? a[4] : juce::String());
                if (systemRoute->terminal()) { setApplicationReturnValue(systemRoute->exitCode()); quit(); }
                else startTimer(25);
                return;
            }
            if (a[0] == "--stop-system-route" && a.size() == 2)
            {
                juce::String error;
                const auto self = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
                setApplicationReturnValue(aura::SystemRoute::signalStop(juce::File(a[1]), self, error) ? 0 : 1);
                quit(); return;
            }
            if (a[0] == "--dsp-worker" && (a.size() == 3 || a.size() == 4))
            {
                dspWorker = std::make_unique<aura::DspWorker>();
                auto error = dspWorker->initialise(a[1], juce::File(a[2]), a.size() == 4 ? juce::File(a[3]) : juce::File());
                if (error.isNotEmpty())
                {
                    setApplicationReturnValue(3);
                    quit();
                }
                else
                {
                    startTimer(16);
                    editorWake.emplace([this]
                    {
                        if (dspWorker && dspWorker->editorOpenWaiting()) timerCallback();
                    });
                }
                return;
            }
            if (a[0] == "--discover-plugin-folder" && a.size() == 3)
            {
                const auto result = aura::discoverPluginFolder(juce::File(a[1]));
                const juce::File out(a[2]);
                out.getParentDirectory().createDirectory();
                setApplicationReturnValue(out.replaceWithText(juce::JSON::toString(result)) ? 0 : 1);
                quit(); return;
            }
            if ((a[0] == "--scan-folder-test" || a[0] == "--scan-folder-cancel-test") && a.size() == 3)
            {
                scanBatchTest = true;
                scanTestView = std::make_unique<aura::RackView>(false, false);
                scanTestOutput = juce::File(a[1]);
                scanTestView->startFolderDiscovery(juce::File(a[2]));
                if (a[0] == "--scan-folder-cancel-test") scanTestView->cancelScans();
                startTimer(100); return;
            }
            if (a[0] == "--scan-test" && a.size() >= 3)
            {
                scanTestView = std::make_unique<aura::RackView>();
                scanTestOutput = juce::File(a[2]);
                scanTestView->startScan(juce::File(a[1]));
                startTimer(100);
                return;
            }
            if ((a[0] == "--scan-batch-test" || a[0] == "--scan-batch-cancel-test") && a.size() >= 3)
            {
                scanBatchTest = true;
                scanTestView = std::make_unique<aura::RackView>(false, false);
                scanTestOutput = juce::File(a[1]);
                juce::Array<juce::File> files;
                for (int i = 2; i < a.size(); ++i) files.add(juce::File(a[i]));
                scanTestView->startScans(files);
                if (a[0] == "--scan-batch-cancel-test") scanTestView->cancelScans();
                startTimer(100);
                return;
            }
            int code = 0;
            juce::var result;
            juce::File out;
            if (a[0] == "--worker-control-test" && (a.size() == 2 || a.size() == 3))
            {
                out = juce::File(a[1]); out.getParentDirectory().createDirectory();
                result = a.size() == 3
                    ? aura::runCaptureFaultShutdownCheck(juce::File::getSpecialLocation(juce::File::currentExecutableFile),
                        juce::File(a[2]), out.getSiblingFile("capture-fault-child"))
                    : aura::runWorkerControlIntegrationTests(juce::File::getSpecialLocation(juce::File::currentExecutableFile), out.getParentDirectory());
                code = int(result["failed"]) > 0 ? 1 : 0;
            }
            else if (a[0] == "--make-worker-session" && a.size() == 3)
            {
                aura::PluginLibrary library;
                aura::Engine engine;
                engine.protection = false;
                if (a[1] == "gain")
                    engine.lanes[0]->gainDb = -6.0205999f;
                else if (a[1] == "trim-demo" || a[1] == "trim-bypass")
                {
                    auto slot = library.builtin("Trim");
                    if (auto* trim = dynamic_cast<aura::Builtin*>(slot->processor.get()))
                        *trim->amount = -12.0f;
                    else code = 1;
                    slot->bypass = a[1] == "trim-bypass";
                    engine.lanes[0]->slots.push_back(std::move(slot));
                }
                else
                {
                    const juce::File source(a[1]);
                    juce::Array<aura::PluginRecord> descriptions;
                    if (source.hasFileExtension("json") && source.getSize() <= 32 * 1024 * 1024)
                    {
                        auto catalog = juce::JSON::parse(source.loadFileAsString());
                        descriptions =
                            library.descriptionsFromJson(catalog.isObject() ? catalog["plugins"] : catalog);
                    }
                    else
                        descriptions = library.scan(source);
                    if (descriptions.isEmpty())
                        code = 1;
                    else
                        engine.lanes[0]->slots.push_back(library.create(descriptions[0], 48000, 256));
                }
                juce::String error;
                if (!code && !engine.hasMissing())
                    result = engine.session(&error);
                else
                    code = 1;
                if (error.isNotEmpty())
                    code = 1;
                out = juce::File(a[2]);
            }
            else if (a[0] == "--color-test" && a.size() >= 2)
            {
                result = aura::runColorTests();
                out = juce::File(a[1]);
                code = static_cast<int>(result["failed"]) > 0 ? 1 : 0;
            }
            else if (a[0] == "--spectral-test" && a.size() >= 2)
            {
                result = aura::runSpectralTests();
                out = juce::File(a[1]);
                code = static_cast<int>(result["failed"]) > 0 ? 1 : 0;
            }
            else if (a[0] == "--self-test" && a.size() >= 2)
            {
                result = aura::runEngineTests();
                out = juce::File(a[1]);
                code = static_cast<int>(result["failed"]) > 0 ? 1 : 0;
            }
            else if (a[0] == "--fixture-test" && a.size() >= 3)
            {
                result = aura::runHostedTests(juce::File(a[1]));
                out = juce::File(a[2]);
                code = static_cast<int>(result["failed"]) > 0 ? 1 : 0;
            }
            else if (a[0] == "--scan" && a.size() >= 3)
            {
                aura::PluginLibrary library;
                auto found = library.scan(juce::File(a[1]));
                auto *object = new juce::DynamicObject();
                object->setProperty("plugins", library.descriptionsToJson(found));
                object->setProperty("error", library.lastScanError);
                result = juce::var(object);
                out = juce::File(a[2]);
                code = found.isEmpty() ? 1 : 0;
            }
            else if (a[0] == "--probe" && a.size() >= 3)
            {
                aura::PluginLibrary library;
                result = probe(library, juce::File(a[1]));
                out = juce::File(a[2]);
                code = static_cast<int>(result["failed"]) > 0 ? 1 : 0;
            }
            else if (a[0] == "--devices" && a.size() >= 2)
            {
                aura::Engine e;
                juce::Array<juce::var> devices;
                for (auto *type : e.deviceTypes())
                {
                    auto *item = new juce::DynamicObject();
                    item->setProperty("backend", type->getTypeName());
                    juce::Array<juce::var> inputs, outputs;
                    for (auto &n : type->getDeviceNames(true))
                        inputs.add(n);
                    for (auto &n : type->getDeviceNames(false))
                        outputs.add(n);
                    item->setProperty("inputs", juce::var(inputs));
                    item->setProperty("outputs", juce::var(outputs));
                    devices.add(juce::var(item));
                }
                result = juce::var(devices);
                out = juce::File(a[1]);
            }
            else if ((a[0] == "--screenshot" || a[0] == "--ui-test") && a.size() >= 2)
            {
                aura::RackView view;
                if (a[0] == "--ui-test")
                {
                    result = view.uiTests();
                    out = juce::File(a[1]);
                    code = static_cast<int>(result["failed"]) > 0 ? 1 : 0;
                }
                else
                {
                    if (a.size() >= 3 && a[2] == "populated")
                    {
                        view.mutateGraph(
                            [&]
                            {
                                view.engine.lanes[0]->slots.push_back(view.library.builtin("Trim"));
                                view.engine.lanes[0]->slots.push_back(view.library.builtin("High-pass"));
                                view.engine.lanes[1]->slots.push_back(view.library.builtin("Warmth"));
                            });
                        view.engine.renameSession("Listening room");
                    }
                    auto error = view.screenshot(juce::File(a[1]));
                    code = error.isNotEmpty() ? 1 : 0;
                }
            }
            else
                code = 2;
            if (out.getFullPathName().isNotEmpty())
            {
                out.getParentDirectory().createDirectory();
                if (!out.replaceWithText(juce::JSON::toString(result)))
                    code = 3;
            }
            setApplicationReturnValue(code);
            quit();
            return;
        }
        // JUCE's Windows lock prefers the Global namespace. Scope to this user
        // and interactive session so another login cannot strand its own UI.
        guiLock = std::make_unique<juce::InterProcessLock>(desktopLockName());
        if (!guiLock->enter(0))
        {
            if (playbackDataLaunch)
            {
                MessageBoxW(nullptr, L"请先退出正在运行的 YourRack，再以新的数据目录启动。", L"YourRack", MB_OK | MB_ICONINFORMATION);
                setApplicationReturnValue(2); quit(); return;
            }
            const bool opened = wiringLaunch && sendWiringRequest(findWiringRequestWindow());
            if (!opened && activateExistingDesktop(loginTray)) juce::MessageManager::broadcastMessage(activationMessage);
            quit(); return;
        }
        juce::MessageManager::getInstance()->registerBroadcastListener(this);
        listensForActivation = true;
        window = std::make_unique<MainWindow>(false, true, developerDesktop, !loginTray, playbackData);
        if (profileUi)
        {
            auto* view = window->systemControl();
            const auto started = view ? view->beginUiResponsivenessProfile(juce::File(a[1]), 12000, 90000)
                : juce::Result::fail("The ordinary system control is unavailable.");
            if (started.failed())
            {
                juce::Logger::writeToLog("UI responsiveness profile refused: " + started.getErrorMessage());
                setApplicationReturnValue(2); quit(); return;
            }
        }
        if (powerSuspended) window->systemPowerChanged(true);
        ordinaryControlInstance = !developerDesktop;
        desktopTray = std::make_unique<aura::DesktopTray>([this] { restoreDesktop(); }, [this] { systemRequestedQuit(); },
            [this] { return window ? window->backgroundMuteAction() : aura::DesktopTray::MuteAction{}; },
            [this] { return window ? window->backgroundSystemOutputAction() : aura::DesktopTray::SystemOutputAction{}; },
            [this]
            {
                const auto registration = aura::LoginStartup::inspect();
                const bool currentVersion = registration.state == aura::LoginStartup::State::registered;
                const bool editable = registration.state == aura::LoginStartup::State::absent || currentVersion
                    || registration.state == aura::LoginStartup::State::otherVersion;
                auto choice = [this,registration,currentVersion,editable](aura::LoginStartup::Mode mode)
                {
                    const bool automatic = mode == aura::LoginStartup::Mode::connect;
                    const bool selected = currentVersion && registration.mode == mode;
                    auto caption = juce::String::fromUTF8(automatic ? "登录后自动接通上次声路" : "登录后托盘待机");
                    if (selected) caption += juce::String::fromUTF8(" · 已登记");
                    else if (registration.state == aura::LoginStartup::State::otherVersion) caption += juce::String::fromUTF8(" · 改用此版本");
                    else if (!editable) caption += juce::String::fromUTF8(" · 登录项不可更新");
                    const bool configured = !automatic || selected || (window && window->loginConnectionConfigured());
                    if (automatic && !configured) caption += juce::String::fromUTF8(" · 先确认系统接线");
                    return aura::DesktopTray::LoginChoice{caption,editable && configured,selected,[this,registration,selected,mode,automatic]
                    {
                        if (desktopClosing || !window) return;
                        window->cancelLoginConnection();
                        if (automatic && !selected && !window->loginConnectionConfigured()) return;
                        const auto outcome = aura::LoginStartup::setRegistered(!selected,registration,mode);
                        if (outcome.failed())
                        {
                            restoreDesktop();
                            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                juce::String::fromUTF8("登录项未能更新"), outcome.getErrorMessage(), "OK", window.get());
                        }
                    }};
                };
                return aura::DesktopTray::LoginAction{choice(aura::LoginStartup::Mode::standby),choice(aura::LoginStartup::Mode::connect)};
            });
        completeDesktopLaunch(*window, loginTray, desktopTray->available());
        createWiringRequestWindow();
        if (wiringLaunch)
            if (auto* view = window->systemControl())
                view->showWiringFromInputSetup();
        if (loginConnect) window->beginLoginConnection(desktopTray->available());
        window->onWindowClose = [this]
        {
            window->cancelLoginConnection();
            closeDesktopWindow(*window, desktopTray && desktopTray->available(), desktopClosing, [this] { systemRequestedQuit(); });
        };
        startTimer(1000);
    }
    void shutdown() override
    {
        if (ordinaryControlInstance && window && window->uiTeardownFallbackSafe())
            aura::armUiExitBudget(juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                .getChildFile("AURA").getChildFile("Shutdown"));
        stopTimer();
        if (wiringRequestWindow != nullptr) DestroyWindow(std::exchange(wiringRequestWindow, nullptr));
        desktopTray.reset();
        draftExitPromptPending = false;
        quitDraftPrompt.reset();
        ingressSetupWindow.reset();
        if (listensForActivation) juce::MessageManager::getInstance()->deregisterBroadcastListener(this);
        listensForActivation = false;
        systemRoute.reset();
        playbackProbe.reset();
        sessionAuthoring.reset();
        scanTestView.reset();
        editorWake.reset();
        dspWorker.reset();
        window.reset();
        guiLock.reset();
    }
    void systemRequestedQuit() override
    {
        if (ingressSetupWindow) { ingressSetupWindow->closeButtonPressed(); return; }
        if (window && window->hasEditingDraft() && !draftExitConfirmed)
        {
            if (draftExitPromptPending) return;
            draftExitPromptPending = true;
            juce::Component::SafePointer<MainWindow> safe(window.get());
            quitDraftPrompt = makeDraftExitPrompt(window->getContentComponent(), [this, safe](int choice)
                {
                    juce::MessageManager::callAsync([this, safe, choice]
                    {
                        if (!safe || !draftExitPromptPending) return;
                        draftExitPromptPending = false;
                        quitDraftPrompt.reset();
                        if (choice == 1) { draftExitConfirmed = true; systemRequestedQuit(); }
                    });
                });
            return;
        }
        if (window) window->cancelLoginConnection();
        if (playbackProbe) { playbackProbe->requestStop(); return; }
        if (sessionAuthoring && !sessionAuthoring->terminal()) { sessionAuthoring->requestCancel(); return; }
        if (systemRoute && !systemRoute->terminal()) { systemRoute->requestStop(); return; }
        if (window && !window->requestClose()) { desktopClosing = true; startTimer(25); return; }
        quit();
    }
    void anotherInstanceStarted(const juce::String &) override { restoreDesktop(); }
    void suspended() override { powerSuspended = true; if (window) window->systemPowerChanged(true); }
    void resumed() override { powerSuspended = false; if (window) window->systemPowerChanged(false); }

  private:
    inline static const juce::String activationMessage{"org.aura.system-control.activate.v1"};
    static constexpr auto wiringLaunchArgument = "--open-system-wiring";
    static constexpr auto wiringRequestClass = L"YourRack.WiringRequest.v1";
    static constexpr UINT showWiringMessage = WM_APP + 1;
    static juce::String desktopLockName()
    {
        DWORD interactiveSession = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &interactiveSession);
        const auto userKey = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getFullPathName().hashCode64();
        return "AURA-System-Control-v1-" + juce::String(userKey) + "-" + juce::String(interactiveSession);
    }
    static HWND findWiringRequestWindow()
    {
        const auto name = desktopLockName();
        return FindWindowExW(HWND_MESSAGE, nullptr, wiringRequestClass, name.toWideCharPointer());
    }
    static bool sendWiringRequest(HWND target)
    {
        DWORD_PTR accepted = 0;
        return target != nullptr && SendMessageTimeoutW(target, showWiringMessage, 0, 0,
            SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 350, &accepted) != 0 && accepted == 1;
    }
    static aura::IngressWiringHandoff openWiringFromSetup()
    {
        using Result = aura::IngressWiringHandoff;
        if (const auto target = findWiringRequestWindow())
            return sendWiringRequest(target) ? Result::opened : Result::unavailable;

        // The standalone setup package carries the full desktop binary under
        // the setup filename. Reuse those exact bytes with a stopped UI mode.
        const auto self = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        const std::wstring app = self.getFullPathName().toWideCharPointer();
        std::wstring command = (self.getFullPathName().quoted() + " " + wiringLaunchArgument).toWideCharPointer();
        STARTUPINFOW startup{}; startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(app.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
            nullptr, nullptr, &startup, &process)) return Result::unavailable;
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return Result::launching;
    }
    void createWiringRequestWindow()
    {
        const auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.lpfnWndProc = wiringRequestProcedure;
        type.hInstance = instance;
        type.lpszClassName = wiringRequestClass;
        if (RegisterClassW(&type) == 0) return;
        const auto name = desktopLockName();
        wiringRequestWindow = CreateWindowExW(0, wiringRequestClass, name.toWideCharPointer(), 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
    }
    static LRESULT CALLBACK wiringRequestProcedure(HWND target, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            const auto* arguments = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(target, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(arguments->lpCreateParams));
        }
        if (message == showWiringMessage)
        {
            auto* owner = reinterpret_cast<App*>(GetWindowLongPtrW(target, GWLP_USERDATA));
            if (owner && owner->window && !owner->desktopClosing)
                if (auto* view = owner->window->systemControl())
                {
                    if (!view->showWiringFromInputSetup()) return 0;
                    owner->restoreDesktop();
                    return 1;
                }
            return 0;
        }
        return DefWindowProcW(target, message, wParam, lParam);
    }
    void restoreDesktop()
    {
        if (!window || desktopClosing) return;
        window->cancelLoginConnection();
        window->setVisible(true); window->setMinimised(false); window->toFront(true);
    }
    void actionListenerCallback(const juce::String& message) override
    { if (message == activationMessage) restoreDesktop(); }
    void timerCallback() override
    {
        if (desktopTray && window)
        {
            desktopTray->updateTooltip("YourRack / " + window->backgroundStatus());
            desktopTray->updateInterruption(window->backgroundInterruption(), !window->isVisible() || window->isMinimised());
        }
        if (sessionAuthoring)
        {
            if (sessionAuthoring->service()) { stopTimer(); setApplicationReturnValue(sessionAuthoring->exitCode()); quit(); }
            return;
        }
        if (desktopClosing)
        {
            if (window && window->canClose()) { stopTimer(); quit(); }
            return;
        }
        if (systemRoute)
        {
            systemRoute->poll();
            if (systemRoute->terminal())
            { stopTimer(); setApplicationReturnValue(systemRoute->exitCode()); quit(); }
            return;
        }
        if (dspWorker)
        {
            if (dspWorker->serviceMainThread())
            {
                stopTimer();
                setApplicationReturnValue(dspWorker->exitCode());
                quit();
            }
            return;
        }
        if (scanTestView) ++scanTestTicks;
        if (!scanTestView || scanTestView->scanBusy)
            return;
        stopTimer();
        auto *o = new juce::DynamicObject();
        bool ok = !scanTestView->engine.running && !scanTestView->engine.device &&
                  scanTestView->engine.lanes.size() == 3 && !scanTestView->authoringBusy()
                  && (scanBatchTest || scanTestView->notice.startsWith(juce::String::fromUTF8("导入失败：")));
        o->setProperty("passed", ok);
        o->setProperty("notice", scanTestView->notice);
        o->setProperty("mainThreadTicks", true);
        if (scanBatchTest)
        {
            o->setProperty("timerTicks", scanTestTicks);
            o->setProperty("report", scanTestView->scanReport());
            o->setProperty("catalog", scanTestView->library.descriptionsToJson(scanTestView->library.catalog));
            o->setProperty("busyAfterCompletion", scanTestView->authoringBusy());
            o->setProperty("audioStreamsStarted", false);
            o->setProperty("libraryPersistenceEnabled", false);
            o->setProperty("rackScreenshotError", scanTestView->screenshot(scanTestOutput.withFileExtension(".png")));
            scanTestView->scanResultsButton.onClick();
            bool reportImageWritten = false;
            if (auto* content = scanTestView->scanResultsWindow ? scanTestView->scanResultsWindow->getContentComponent() : nullptr)
            {
                auto stream = scanTestOutput.getSiblingFile(scanTestOutput.getFileNameWithoutExtension() + "-report.png").createOutputStream();
                if (stream && stream->setPosition(0))
                {
                    stream->truncate(); juce::PNGImageFormat png;
                    reportImageWritten = png.writeImageToStream(content->createComponentSnapshot(content->getLocalBounds(), true, 1.5f), *stream);
                }
            }
            o->setProperty("reportImageWritten", reportImageWritten);
        }
        scanTestOutput.getParentDirectory().createDirectory();
        scanTestOutput.replaceWithText(juce::JSON::toString(juce::var(o)));
        setApplicationReturnValue(ok ? 0 : 1);
        quit();
    }
    std::unique_ptr<MainWindow> window;
    std::unique_ptr<juce::DocumentWindow> ingressSetupWindow;
    HWND wiringRequestWindow = nullptr;
    std::unique_ptr<aura::DesktopTray> desktopTray;
    std::unique_ptr<juce::InterProcessLock> guiLock;
    bool listensForActivation = false;
    bool desktopClosing = false;
    bool draftExitPromptPending = false, draftExitConfirmed = false;
    std::unique_ptr<juce::AlertWindow> quitDraftPrompt;
    bool ordinaryControlInstance = false;
    bool powerSuspended = false;
    std::unique_ptr<aura::SystemRoute> systemRoute;
    std::unique_ptr<aura::SystemPlaybackProbe> playbackProbe;
    std::unique_ptr<aura::SessionAuthoring> sessionAuthoring;
    std::unique_ptr<aura::DspWorker> dspWorker;
    std::optional<aura::NativeEditorWake> editorWake;
    std::unique_ptr<aura::RackView> scanTestView;
    juce::File scanTestOutput;
    bool scanBatchTest = false;
    int scanTestTicks = 0;
};
} // namespace
START_JUCE_APPLICATION(App)
