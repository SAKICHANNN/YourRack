#include "IngressSetupWindow.h"
#include "HifiLookAndFeel.h"
#include "PixelDisplay.h"
#include "setup/IngressSetupSession.h"

namespace aura {
namespace {
using Session = setup::IngressSetupSession;
std::pair<juce::String, juce::String> endpointScreen(const Session::Snapshot& state)
{
    if (state.busy)
        return {juce::String::fromUTF8("正在检查入口"), juce::String::fromUTF8("正在读取 Windows 播放设备。")};
    if (state.endpointState == Session::EndpointState::active)
        return {juce::String::fromUTF8("已找到虚拟输入"),
            (state.endpointNames.isNotEmpty() ? state.endpointNames + "\n" : juce::String())
            + juce::String::fromUTF8("打开 YourRack 的「系统接线」，在 INPUT 选择已安装入口。")};
    if (state.endpointState == Session::EndpointState::driverPresent)
        return {juce::String::fromUTF8("已安装驱动 · 入口尚不可用"),
            juce::String::fromUTF8("打开声音设置。在「播放」列表空白处右键，选「显示已禁用的设备」。启用对应虚拟输入后，回来重新检查入口。")};
    const auto detail = state.stage == Session::Stage::installed
        ? juce::String::fromUTF8("驱动已绑定。请在 Windows 声音面板的播放列表中检查 FxSound，再重新检查入口。")
        : juce::String::fromUTF8("请在 Windows 声音面板检查虚拟播放设备是否启用，再重新检查入口。");
    return {juce::String::fromUTF8(state.endpointState == Session::EndpointState::absent
        ? "未找到启用的虚拟输入" : "暂未确认虚拟输入"), detail};
}
class SetupPanel final : public juce::Component, private juce::Timer {
public:
    SetupPanel(const juce::File& bundle, const juce::String& manifest,
               const juce::String& scripts, std::function<IngressWiringHandoff()> openWiring,
               std::function<bool()> openSoundSettings = [] { return juce::Process::openDocument("control.exe", "mmsys.cpl"); })
        : session(bundle, manifest, scripts) {
        setLookAndFeel(&look);
        setName(juce::String::fromUTF8("YourRack 虚拟输入安装"));
        for (auto* button : {&check, &install, &wiring, &soundSettings, &records}) addAndMakeVisible(button);
        check.onClick = [this] {
            if (handoffFeedback.isNotEmpty()) { handoffFeedback.clear(); repaint(); }
            if (session.snapshot().stage == Session::Stage::idle) session.startReview();
            else session.refreshEndpoint();
            refresh();
        };
        install.onClick = [this] {
            if (!session.snapshot().canInstall) return;
            juce::Component::SafePointer<SetupPanel> safe(this);
            juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::WarningIcon,
                juce::String::fromUTF8("安装虚拟输入"),
                juce::String::fromUTF8("目标电脑：") + juce::SystemStats::getComputerName()
                    + juce::String::fromUTF8("\n\n将安装签名的 FxSound 虚拟音频入口。Windows 会请求管理员权限；安装影响的默认播放设置将按检查记录恢复。安装过程中请保持此窗口打开。"),
                juce::String::fromUTF8("安装"), juce::String::fromUTF8("取消"), this,
                juce::ModalCallbackFunction::create([safe](int result) {
                    if (result == 1 && safe != nullptr) {
                        auto* peer = safe->getPeer();
                        safe->session.startInstall(peer ? peer->getNativeHandle() : nullptr);
                        safe->refresh();
                    }
                }));
        };
        records.onClick = [this] {
            const auto directory = session.snapshot().transactionDirectory;
            if (directory.isDirectory()) directory.revealToUser();
        };
        soundSettings.onClick = [this, open = std::move(openSoundSettings)] {
            if (!canOpenSoundSettings(state)) return;
            if (!open()) handoffFeedback = juce::String::fromUTF8("声音设置未能打开。可通过 Windows 开始菜单打开「更改系统声音」。");
            else handoffFeedback.clear();
            repaint();
        };
        wiring.onClick = [this, open = std::move(openWiring)] {
            if (!canOpenWiring(session.snapshot())) return;
            switch (open ? open() : IngressWiringHandoff::unavailable)
            {
                case IngressWiringHandoff::opened:
                    handoffFeedback = juce::String::fromUTF8("已打开系统接线。请在 INPUT 选择入口。"); break;
                case IngressWiringHandoff::launching:
                    handoffFeedback = juce::String::fromUTF8("正在打开 YourRack。请在系统接线中选择入口。"); break;
                case IngressWiringHandoff::unavailable:
                    handoffFeedback = juce::String::fromUTF8("暂时无法打开系统接线。请在 YourRack 主程序中重试。"); break;
            }
            repaint();
        };
        setSize(760, 490);
        session.refreshEndpoint();
        refresh();
    }
    ~SetupPanel() override { stopTimer(); setLookAndFeel(nullptr); }
    bool canClose() const { return session.canClose(); }
    void closeRefused() { closeHint = true; repaint(); }
    void paint(juce::Graphics& g) override {
        hifi::controlFascia(g, getLocalBounds(), true);
        g.setColour(juce::Colour(0xffd8d4c9));
        g.setFont(juce::Font(juce::FontOptions(27.f, juce::Font::bold)));
        g.drawText("YourRack", 36, 28, 300, 36, juce::Justification::centredLeft);
        g.setFont(juce::Font(juce::FontOptions(14.f)));
        g.setColour(juce::Colour(0xffa9a69e));
        g.drawText(juce::String::fromUTF8("虚拟输入"), 36, 61, 300, 24, juce::Justification::centredLeft);
        const juce::Rectangle<int> screen(34, 120, getWidth()-68, 224);
        hifi::inset(g, screen);
        const auto colour = state.stage == Session::Stage::failed ? juce::Colour(0xffedae83) : juce::Colour(0xfff0dcae);
        hifi::screenText(g, "SYSTEM INPUT", screen.reduced(23).withHeight(23), 13.f, colour.withAlpha(.65f));
        juce::String title, detail;
        switch (state.stage) {
            case Session::Stage::idle:
                if (state.busy)
                {
                    title = juce::String::fromUTF8("正在查找虚拟输入");
                    detail = juce::String::fromUTF8("正在读取 Windows 音频设备。");
                }
                else
                {
                    title = juce::String::fromUTF8(state.endpointState == Session::EndpointState::absent
                        ? "未找到启用的虚拟输入" : "暂未确认虚拟输入");
                    detail = juce::String::fromUTF8("检查安装条件，或在 Windows 声音设置中启用已有的虚拟音频设备。");
                }
                break;
            case Session::Stage::checking:
                title = juce::String::fromUTF8("正在检查");
                detail = juce::String::fromUTF8("正在查找已安装的音频入口。需要新装时才会核对安装文件。"); break;
            case Session::Stage::existingInput:
            case Session::Stage::installed:
            {
                const auto endpoint = endpointScreen(state);
                title = endpoint.first;
                detail = endpoint.second;
                break;
            }
            case Session::Stage::readyToInstall:
                title = juce::String::fromUTF8("可以安装虚拟输入");
                detail = juce::String::fromUTF8("安装条件检查通过。点击安装后将请求管理员权限；取消不会自动重试。目标：")
                    + juce::SystemStats::getComputerName(); break;
            case Session::Stage::installing:
                title = juce::String::fromUTF8("正在安装");
                detail = juce::String::fromUTF8("请完成 Windows 管理员权限确认，并等待安装结果。保持此窗口打开。"); break;
            case Session::Stage::failed:
                title = juce::String::fromUTF8("未能完成"); detail = state.detail; break;
        }
        hifi::screenText(g, title,
            {58, 175, getWidth()-116, 44}, 24.f, colour);
        hifi::screenText(g, detail,
            {58, 233, getWidth()-116, 83}, 14.f, colour.withAlpha(.8f), juce::Justification::topLeft, 3);
        hifi::screenText(g, closeHint && state.busy ? juce::String::fromUTF8("正在处理，请保持窗口打开，可查看记录。")
            : handoffFeedback.isNotEmpty() ? handoffFeedback
            : (state.stage == Session::Stage::installed || state.stage == Session::Stage::installing || state.stage == Session::Stage::failed
                ? juce::String::fromUTF8("请保留本次记录。") : juce::String::fromUTF8("检查不会安装驱动。")),
            {36, 432, getWidth()-72, 24}, 12.f, juce::Colour(0xffbcb4a2));
    }
    void resized() override {
        check.setBounds(36, 370, 208, 42); install.setBounds(264, 370, 236, 42);
        wiring.setBounds(install.getBounds());
        soundSettings.setBounds(install.getBounds());
        records.setBounds(520, 370, 204, 42);
    }
    Session session;
    juce::TextButton check{juce::String::fromUTF8("检查安装条件")};
    juce::TextButton install{juce::String::fromUTF8("安装虚拟输入…")};
    juce::TextButton wiring{juce::String::fromUTF8("打开 YourRack 接线")};
    juce::TextButton soundSettings{juce::String::fromUTF8("打开 Windows 声音设置")};
    juce::TextButton records{juce::String::fromUTF8("查看记录")};
    void refresh() {
        auto next = session.snapshot();
        if (next.busy && !isTimerRunning()) startTimer(100);
        if (!next.busy) stopTimer();
        displaySnapshot(std::move(next));
    }
    void displaySnapshot(Session::Snapshot next) {
        if (displayedState && state.stage == next.stage && state.busy == next.busy
            && state.canInstall == next.canInstall && state.endpointState == next.endpointState
            && state.endpointNames == next.endpointNames && state.transactionDirectory == next.transactionDirectory
            && state.detail == next.detail)
            return;
        displayedState = true;
        state = std::move(next);
        const bool canRefresh = state.stage == Session::Stage::existingInput || state.stage == Session::Stage::installed;
        check.setButtonText(juce::String::fromUTF8(canRefresh ? "重新检查入口" : "检查安装条件"));
        check.setEnabled(!state.busy && (state.stage == Session::Stage::idle || canRefresh));
        install.setEnabled(!state.busy && state.canInstall);
        wiring.setVisible(canOpenWiring(state));
        soundSettings.setVisible(canOpenSoundSettings(state));
        install.setVisible(state.stage == Session::Stage::readyToInstall || state.stage == Session::Stage::installing);
        records.setVisible(state.transactionDirectory.isDirectory());
        repaint();
    }
private:
    static bool canOpenSoundSettings(const Session::Snapshot& candidate)
    {
        return !candidate.busy && candidate.endpointState != Session::EndpointState::active
            && (candidate.stage == Session::Stage::existingInput || candidate.stage == Session::Stage::installed);
    }
    static bool canOpenWiring(const Session::Snapshot& candidate)
    {
        return !candidate.busy && candidate.endpointState == Session::EndpointState::active
            && (candidate.stage == Session::Stage::existingInput || candidate.stage == Session::Stage::installed);
    }
    void timerCallback() override { session.poll(); refresh(); }
    hifi::LookAndFeel look;
    Session::Snapshot state;
    juce::String handoffFeedback;
    bool closeHint = false, displayedState = false;
};
class SetupWindow final : public juce::DocumentWindow {
public:
    SetupWindow(const juce::File& bundle, const juce::String& manifest,
        const juce::String& scripts, std::function<void()> closed, std::function<IngressWiringHandoff()> openWiring)
        : DocumentWindow(juce::String::fromUTF8("YourRack · 虚拟输入"),
              juce::Colour(0xff252421), DocumentWindow::closeButton), onClosed(std::move(closed)) {
        setUsingNativeTitleBar(true); setContentOwned(new SetupPanel(bundle, manifest, scripts, std::move(openWiring)), true);
        setResizable(false, false); centreWithSize(760, 490); setVisible(true);
    }
    void closeButtonPressed() override {
        auto* panel = static_cast<SetupPanel*>(getContentComponent());
        if (panel->canClose()) { if (onClosed) onClosed(); }
        else panel->closeRefused();
    }
private:
    std::function<void()> onClosed;
};
}
std::unique_ptr<juce::DocumentWindow> createIngressSetupWindow(const juce::File& bundle,
    const juce::String& manifest, const juce::String& scripts, std::function<void()> closed,
    std::function<IngressWiringHandoff()> openWiring) {
    return std::make_unique<SetupWindow>(bundle, manifest, scripts, std::move(closed), std::move(openWiring));
}
juce::var runIngressSetupUiChecks(const juce::File& bundle, const juce::String& manifest,
    const juce::String& scripts, const juce::File& evidence) {
    auto* result = new juce::DynamicObject(); juce::Array<juce::var> checks; int failed = 0;
    const auto record = [&](const juce::String& name, bool passed) {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); if (!passed) ++failed;
    };
    evidence.createDirectory();
    int handoffs = 0, settingsOpened = 0;
    SetupPanel panel(bundle, manifest, scripts, [&] { ++handoffs; return IngressWiringHandoff::launching; },
        [&] { ++settingsOpened; return true; });
    record("initialInstallHiddenAndDisabled", !panel.install.isVisible() && !panel.install.isEnabled());
    record("openingDoesNotLaunchSystemWiring", handoffs == 0);
    const auto awaitTerminal = [](Session& session) {
        const auto deadline = juce::Time::getMillisecondCounterHiRes() + 120000.;
        while (session.snapshot().busy && juce::Time::getMillisecondCounterHiRes() < deadline) {
            session.poll(); juce::Thread::sleep(50);
        }
    };
    record("discoveryCloseGuard", !panel.session.snapshot().busy || !panel.canClose());
    awaitTerminal(panel.session);
    panel.refresh(); const auto state = panel.session.snapshot();
    record("discoveryTerminated", !state.busy);
    record("existingInputDetectedOnOpenWithoutReview", state.stage == Session::Stage::existingInput
        && handoffs == 0 && panel.check.isEnabled() && state.transactionDirectory == juce::File());
    record("existingInstallDisabled", !panel.install.isEnabled());
    record("namedEndpointFound", state.endpointState == Session::EndpointState::active && state.endpointNames.isNotEmpty());
    record("activeInputReplacesInstallWithWiringAction", panel.wiring.isVisible() && !panel.install.isVisible());
    panel.wiring.onClick();
    record("oneExplicitHandoffKeepsTheInstallationTransaction", handoffs == 1
        && panel.session.snapshot().transactionDirectory == state.transactionDirectory && !panel.session.snapshot().canInstall);
    auto offline = state;
    offline.endpointState = Session::EndpointState::absent;
    record("driverOnlyDoesNotClaimAnActiveEndpoint", endpointScreen(offline).first == juce::String::fromUTF8("未找到启用的虚拟输入"));
    offline.endpointState = Session::EndpointState::inconclusive;
    record("partialDiscoveryDoesNotClaimAbsence", endpointScreen(offline).first == juce::String::fromUTF8("暂未确认虚拟输入"));
    offline.endpointState = Session::EndpointState::driverPresent;
    offline.endpointNames.clear();
    panel.displaySnapshot(offline);
    record("knownDriverOffersSettingsAndRecheckBeforeAnyNewInstall",
        Session::useExistingInput(offline.endpointState) && panel.soundSettings.isVisible()
        && panel.check.isEnabled() && !panel.wiring.isVisible() && !panel.install.isVisible() && !panel.install.isEnabled()
        && endpointScreen(offline).first.contains(juce::String::fromUTF8("已安装驱动")));
    panel.soundSettings.onClick();
    record("knownDriverSettingsOpensOnlyOnExplicitAction", settingsOpened == 1 && handoffs == 1);
    {
        auto stream = evidence.getChildFile("driver-present.png").createOutputStream();
        record("driverPresentScreenshotWritten", stream && juce::PNGImageFormat().writeImageToStream(
            panel.createComponentSnapshot(panel.getLocalBounds(), true, 1.0f), *stream));
    }
    panel.displaySnapshot(state);
    panel.soundSettings.onClick();
    record("recoveredEndpointRestoresWiringAndRejectsStaleSettingsAction",
        panel.wiring.isVisible() && !panel.soundSettings.isVisible() && settingsOpened == 1);
    panel.check.onClick();
    awaitTerminal(panel.session);
    panel.refresh();
    const auto refreshed = panel.session.snapshot();
    record("recheckIsReadOnlyAndRetainsTheReview", !refreshed.busy && !refreshed.canInstall
        && refreshed.stage == state.stage && refreshed.transactionDirectory == state.transactionDirectory
        && refreshed.endpointState == state.endpointState && refreshed.endpointNames == state.endpointNames);
    record("terminalCanClose", panel.canClose());
    record("recordsButtonReflectsWhetherAnInstallationReviewRan", panel.records.isVisible() == state.transactionDirectory.isDirectory());
    record("existingEndpointNeedsNoBundleReview", state.endpointState == Session::EndpointState::active
        && state.transactionDirectory == juce::File());
    result->setProperty("title", state.title); result->setProperty("detail", state.detail);
    result->setProperty("detectedInputs", state.endpointNames);
    result->setProperty("transactionDirectory", state.transactionDirectory.getFullPathName());
    const auto screenshot = evidence.getChildFile("existing-input.png");
    auto stream = screenshot.createOutputStream();
    record("screenshotWritten", stream && juce::PNGImageFormat().writeImageToStream(
        panel.createComponentSnapshot(panel.getLocalBounds(), true, 1.5f), *stream));
    stream.reset();
    Session badManifest(bundle, juce::String::repeatedString("0", 64), scripts);
    badManifest.startReview();
    awaitTerminal(badManifest);
    const auto refused = [](const Session::Snapshot& snapshot)
    {
        return !snapshot.busy && !snapshot.canInstall && (snapshot.stage == Session::Stage::failed
            || (snapshot.stage == Session::Stage::existingInput && snapshot.transactionDirectory == juce::File()));
    };
    record("wrongManifestCannotEnableInstallation", refused(badManifest.snapshot()));
    Session badScripts(bundle, manifest, juce::String::repeatedString("0", 64));
    badScripts.startReview();
    awaitTerminal(badScripts);
    record("wrongScriptsCannotEnableInstallation", refused(badScripts.snapshot()));
    result->setProperty("checks", checks); result->setProperty("failed", failed);
    result->setProperty("installInvoked", false); result->setProperty("audioStreamsStarted", false);
    return juce::var(result);
}
}
