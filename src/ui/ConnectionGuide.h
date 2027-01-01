#pragma once
#include "PanelTooltip.h"
#include "HifiLookAndFeel.h"
#include "InputFormatGuidance.h"
#include "transport/EndpointCatalog.h"
#include <array>
#include <optional>

namespace aura
{
// Read-only view of controller state. Navigation opens owner controls or
// Windows settings; it never installs, queries devices or starts a stream.
class ConnectionGuide final : public juce::Component, public juce::TooltipClient
{
public:
    struct PlayerPlayback
    {
        juce::String windows, media;
        bool exclusive = false, holdsDefault = false;
        bool consoleToInput = false, mediaToInput = false;
        bool viaReceiver = false, sharedRaw = false;
        struct StopPlan
        {
            juce::String console, media;
            bool retainInput = false;
            bool operator==(const StopPlan&) const = default;
        };
        std::optional<StopPlan> stop;
        // Present only for the checked, independent player connection. With a
        // cable receiver, this is the render end the player can actually select.
        juce::String playerEntry;
        bool feedsRack() const { return consoleToInput || mediaToInput; }
        bool playerOnly() const { return !feedsRack() && !stop && playerEntry.isNotEmpty(); }
        // An existing Windows input has no restore lease. A split default
        // may *also* start playing directly when the exclusive DAC is released.
        juce::String manualStopCaption() const
        {
            if (stop) return {};
            if (holdsDefault)
            {
                if (consoleToInput) return u("停止后常规可能无声，媒体可能更响");
                if (mediaToInput) return u("停止后媒体可能无声，常规可能更响");
                return u("停止后解除独占，直出可能更响");
            }
            if (consoleToInput && mediaToInput) return u("停止后仍走此输入，可能无声");
            if (consoleToInput) return u("停止后常规仍走此输入，可能无声");
            if (mediaToInput) return u("停止后媒体仍走此输入，可能无声");
            return {};
        }
        bool operator==(const PlayerPlayback&) const = default;
    };
    struct AsioSelection
    {
        juce::String driver;
        uint32_t left = 0, right = 1;
        bool system = false;
        struct NativeInput
        {
            uint32_t left = 0, right = 1;
            juce::String leftName, rightName, playbackName, recoveryName;
            bool queried = false, playbackSelected = false, playbackAvailable = false;
            bool recoverySelected = false, recoveryAvailable = false;
        };
        std::optional<NativeInput> nativeInput;
    };
    ConnectionGuide(std::function<void()> refreshAction, std::function<void()> returnAction,
                    std::function<void()> configureAction = {})
    {
        setLookAndFeel(&theme);
        addChildComponent(inputMeter);
        addChildComponent(outputMeter);
        settings.setComponentID("guideSoundSettings"); apps.setComponentID("guideAppOutputs");
        refresh.setComponentID("guideRefresh"); back.setComponentID("guideReturn");
        more.setComponentID("guideConnectionDetails");
        configure.setComponentID("guideConfigureWiring"); entryHelp.setComponentID("guideEntryHelp");
        driverLink.setComponentID("guideDriverWebsite");
        fxSoundLink.setComponentID("guideFxSoundWebsite");
        findNewInput.setComponentID("guideFindNewInput");
        manualInput.setComponentID("guideChooseManualInput");
        manualInput.setTooltip(u("打开原有输入设备列表，可选择其他虚拟音频设备。"));
        manualInput.setWantsKeyboardFocus(true);
        playerScope.setComponentID("guidePlayerInstructions"); systemScope.setComponentID("guideSystemInstructions");
        for (auto* button : {&playerScope, &systemScope})
        {
            button->setClickingTogglesState(true); button->setRadioGroupId(0x4155);
            button->setColour(juce::TextButton::buttonOnColourId, juce::Colour(0xff4c585c));
            button->setColour(juce::TextButton::buttonColourId, juce::Colour(0xff252c30));
            button->setColour(juce::TextButton::textColourOnId, hifi::ink);
            button->setColour(juce::TextButton::textColourOffId, hifi::muted);
        }
        playerScope.onClick = [this] { showSystemInstructions(false); };
        systemScope.onClick = [this] { showSystemInstructions(true); };
        showSystemInstructions(false);
        more.setTooltip(u("展开或收起接线细节，只改变说明显示，不改变设备或声音。"));
        more.onClick = [this] { showConnectionDetails(!detailsVisible); };
        entryHelp.setTooltip(u("查看已有虚拟播放端、线缆接收端和未安装入口时的接法；只切换说明。"));
        entryHelp.onClick = [this] { showEntryHelp(!entryHelpVisible); };
        driverLink.setTooltip(u("打开 VB-Audio 官方独立驱动页面。安装由厂商工具执行，需要管理员权限和重启；YourRack 不会下载、安装或捆绑驱动。此链接不代表已解决本机 CABLE 的音频限制。"));
        driverLink.onClick = [this]
        { openNavigation("https://vb-audio.com/Cable/", {}, u("未能打开网页；请在浏览器访问 https://vb-audio.com/Cable/")); };
        fxSoundLink.setTooltip(u("打开 FxSound 官方下载页。安装后可退出 FxSound 应用，再用 YourRack 查找虚拟播放端。"));
        fxSoundLink.onClick = [this]
        { openNavigation("https://www.fxsound.com/download", {}, u("未能打开网页；请在浏览器访问 https://www.fxsound.com/download")); };
        findNewInput.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff59482e));
        findNewInput.setColour(juce::TextButton::textColourOffId, hifi::ink);
        findNewInput.onClick = [this]
        { if (findNewInput.isVisible() && findNewInput.isEnabled() && onFindNewInput) onFindNewInput(); };
        configureRequested = std::move(configureAction);
        configure.onClick = [this] { if (configure.isEnabled() && configureRequested) configureRequested(); };
        configure.setEnabled(bool(configureRequested));
        updateGuideActions();
        settings.onClick = [this]
        {
            openNavigation(settingsNavigationTarget(), "mmsys.cpl",
                u("未能打开 Windows 设置；请从 系统设置 → 声音 手动进入。"));
        };
        apps.onClick = [this]
        {
            if (systemInstructions)
            {
                if (onSystemControl) onSystemControl();
                else if (back.onClick) back.onClick();
                return;
            }
            openNavigation("ms-settings:apps-volume", {},
                u("未能打开 Windows 设置；请从 系统设置 → 声音 手动进入。"));
        };
        refresh.onClick = [this, refreshAction] { if (refresh.isEnabled() && refreshAction) refreshAction(); };
        back.onClick = std::move(returnAction);
        for (auto* button : {&settings, &apps, &refresh, &back, &more, &entryHelp, &fxSoundLink, &driverLink, &findNewInput, &configure, &playerScope, &systemScope})
        { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
        addChildComponent(manualInput);
        showConnectionDetails(false);
        setSize(820, 810);
    }
    ~ConnectionGuide() override { setLookAndFeel(nullptr); }
    void update(const RenderEndpoint& input, const RenderEndpoint& target, const InputOptions& queriedInput,
                const OutputOptions& queriedOutput, uint32_t selectedRate, uint32_t selectedPeriod,
                int selectedMode, bool deferred, const juce::String& phase, std::optional<AsioSelection> asioSelection = {},
                bool keepInputOnStop = false, bool configurationEditable = true,
                const juce::String& pairedPlaybackName = {}, bool noDevicesChosen = false,
                std::optional<PlayerPlayback> playback = {})
    {
        // Lifecycle updates can arrive every 25 ms. Keep the plates stable.
        // Only their two narrow windows follow the faster meter clock.
        const bool samePath = playerLayout && playerPlayback == playback
            && source.id == input.id && source.name == input.name && output.id == target.id && output.name == target.name;
        source = input; output = target; inputFormat = queriedInput; outputFormat = queriedOutput;
        rate = selectedRate; period = selectedPeriod; mode = selectedMode; status = phase; stale = deferred;
        asio = std::move(asioSelection);
        const bool compatible = playback && (playback->viaReceiver
            ? route() == Route::capture && ((playback->consoleToInput && playback->mediaToInput)
                || (playback->playerOnly() && playback->playerEntry == pairedPlaybackName))
            : route() == Route::render);
        playerPlayback = !asio && compatible && !output.id.empty() && !source.name.empty()
            && !output.name.empty() ? std::move(playback) : std::nullopt;
        capturePlayback = !asio && !source.id.empty() && source.flow == EndpointFlow::capture
            ? pairedPlaybackName : juce::String{};
        retainInputOnStop = keepInputOnStop;
        // Opening Settings only navigates. Keep the direct-output recovery path
        // reachable while audio runs; endpoint reads still wait for ownership.
        settings.setEnabled(true); apps.setEnabled(true); refresh.setEnabled(!deferred);
        findNewInput.setEnabled(bool(onFindNewInput) && !deferred && configurationEditable);
        configure.setEnabled(bool(configureRequested) && !deferred && configurationEditable);
        firstWiringAvailable = noDevicesChosen && !asio && source.id.empty() && output.id.empty() && configure.isEnabled();
        if (!samePath || !playerPlayback)
        {
            clearPathMeters();
            updateGuideActions();
            updateSectionVisibility();
        }
    }
    void showConnectionDetails(bool visible)
    {
        detailsVisible = visible;
        if (visible) entryHelpVisible = false;
        updateSectionVisibility();
    }
    void showEntryHelp(bool visible, bool entryNotFound = false, bool knownDriverUnavailable = false)
    {
        entryHelpVisible = visible;
        showNewEntryFirst = visible && entryNotFound;
        checkExistingEntry = showNewEntryFirst && knownDriverUnavailable;
        launchErrorMessage.clear();
        findNewInput.setButtonText(u(checkExistingEntry ? "重新查找入口" : "查找新入口"));
        if (visible) detailsVisible = false;
        resized();
        updateSectionVisibility();
    }
    bool entrySetupVisible() const { return entryHelpVisible && showNewEntryFirst && !nativeInputRoute(); }
    bool playerPathVisible() const { return playerLayout; }
    void clearPathMeters()
    {
        inputMeter.update(0, 0, false);
        outputMeter.update(0, 0, false);
    }
    std::function<void()> onPlayerLayoutChanged;
    void showSystemInstructions(bool system)
    {
        systemInstructions = system;
        playerScope.setToggleState(!system, juce::dontSendNotification);
        systemScope.setToggleState(system, juce::dontSendNotification);
        updateGuideActions();
        updateSectionVisibility();
    }
    juce::String sourceSummary() const
    {
        if (nativeInputRoute()) return u("同驱动 ASIO 输入：") + nativeInputPair()
            + u(asio->nativeInput->queried ? " · 通道查询快照，启动时核验" : " · 通道名称未查询，启动时核验");
        if (source.id.empty()) return u(firstSystemWiring() ? "尚未选择系统声音入口" : "尚未选择入口 · 回主控选虚拟线缆接收端或虚拟播放端");
        if (InputFormatGuidance::needsStereo(inputFormat)) return InputFormatGuidance::summary(inputFormat);
        if (!inputFormat.supported) return u("入口格式查询失败 · HRESULT 0x") + juce::String::toHexString(uint32_t(inputFormat.error)).paddedLeft('0', 8);
        return u(source.flow == EndpointFlow::capture ? "所选录音接收端共享格式：" : "所选入口共享格式：")
            + juce::String(inputFormat.sampleRate / 1000.0, 1) + " kHz / " + juce::String(inputFormat.channels) + " ch"
            + InputFormatGuidance::conversionSuffix(inputFormat);
    }
    juce::String outputSummary() const
    {
        if (asio)
        {
            if (asio->driver.isEmpty()) return u("尚未选择 ASIO 驱动 · 回主控选择厂商驱动");
            if (asio->left == asio->right || !rate || !period) return u("ASIO 请求待核对 · 检查左右声道、采样率和 buffer");
            return u("ASIO 请求 · ") + juce::String(rate / 1000.0, 1) + " kHz / " + juce::String(period)
                + u(" 帧 · 左 ") + juce::String(asio->left + uint64_t(1)) + u(" / 右 ") + juce::String(asio->right + uint64_t(1))
                + u(" · 启动时核验");
        }
        if (output.id.empty()) return u(firstSystemWiring() ? "尚未选择耳机或音箱" : "尚未选择 · 回主控选你的耳机或音箱（DAC）");
        if (!source.id.empty() && juce::String(source.id.c_str()).equalsIgnoreCase(juce::String(output.id.c_str())))
            return u("入口与 DAC 相同 · 请在主控选择两个不同设备");
        if (!outputFormat.supported || outputFormat.sampleRate != rate || !period
            || mode < 1 || mode > 3 || outputFormat.exclusive != (mode == 2) || outputFormat.raw != (mode == 3)
            || std::find(outputFormat.periods.begin(), outputFormat.periods.end(), period) == outputFormat.periods.end())
            return u("尚无可用输出配置 · 返回主控核对模式、采样率和 buffer");
        return u(mode == 2 ? "独占输出请求" : mode == 3 ? "共享 RAW 请求" : "共享输出配置")
            + u(" · 请求 ") + juce::String(rate / 1000.0, 1) + " kHz / " + juce::String(period)
            + u(" 帧 · 查询通过，启动结果仍需确认");
    }
    juce::String getTooltip() override
    {
        if (playerLayout) return playerPathSummary() + u("\n输入和输出显示机架内的信号。输出电平不代表扬声器实际音量。");
        auto text = nativeInputRoute() ? sourceSummary() + u("\nWindows 播放总线：") + nativePlaybackName()
            : u("所选 YourRack 入口：") + (source.id.empty() ? u("尚未选择") : juce::String(source.name.c_str()));
        if (nativeInputRoute())
        {
            const auto& native = *asio->nativeInput;
            text += u("\n接线中保存的恢复输出：") + (native.recoveryAvailable ? native.recoveryName
                : u(native.recoverySelected ? "已保存，当前设备快照中不可用" : "尚未选择"));
            text += u("\n播放总线到 ASIO 输入的硬件路由尚未验证；不要将处理输出回送输入。");
        }
        text += u("\n所选听音输出：") + (asio ? asio->driver.isEmpty() ? u("尚未选择 ASIO 驱动") : asio->driver
            : output.id.empty() ? u("尚未选择") : juce::String(output.name.c_str()));
        if (asio) text += "\n" + outputSummary() + u(asio->system ? " · 系统接线" : " · 手动接线");
        if (route() == Route::capture)
            text += capturePlayback.isNotEmpty() ? u("\n所选配对播放端：") + capturePlayback
                : u("\n对应虚拟播放端尚未核验，请手动确认配对。");
        return text;
    }
    void resized() override
    {
        if (playerLayout)
        {
            playerScope.setBounds(28, 22, 144, 30);
            systemScope.setBounds(180, 22, 176, 30);
            inputMeter.setBounds(40, 156, 248, 18);
            outputMeter.setBounds(532, 156, 248, 18);
            apps.setBounds(597, 207, 191, 34);
            more.setBounds(28, 379, 170, 32);
            entryHelp.setBounds(210, 379, 170, 32);
            return;
        }
        if (entrySetupVisible())
        {
            const int right = getWidth() - 62;
            settings.setBounds(right - 226, 81, 226, 42);
            fxSoundLink.setBounds(right - 264, 81, 128, 42);
            driverLink.setBounds(right - 128, 81, 128, 42);
            findNewInput.setBounds(right - 226, 177, 226, 44);
            manualInput.setBounds(right - 226, getHeight() - 68, 226, 38);
            return;
        }
        const int x = getWidth() - 34 - 14 - 184;
        configure.setBounds(x, rowTop(0) + 5, 184, 26);
        settings.setBounds(x, rowTop(0) + (entryHelpVisible && checkExistingEntry ? 5 : 35), 184, 26);
        const int downloadRow = rowTop(showNewEntryFirst ? 0 : 2);
        const int linksTop = downloadRow + (showNewEntryFirst ? 5 : 18);
        const int linksHeight = showNewEntryFirst ? 26 : 30;
        fxSoundLink.setBounds(x, linksTop, 87, linksHeight);
        driverLink.setBounds(x + 93, linksTop, 91, linksHeight);
        findNewInput.setBounds(x, downloadRow + 35, 184, 27);
        apps.setBounds(x, rowTop(2) + 18, 184, 30);
        more.setBounds(200, 752, 182, 34);
        entryHelp.setBounds(396, 752, 182, 34);
        playerScope.setBounds(150, 108, 210, 28); systemScope.setBounds(372, 108, 250, 28);
        refresh.setBounds(34, 752, 152, 34); back.setBounds(getWidth() - 232, 752, 198, 34);
    }
    void paint(juce::Graphics& g) override
    {
        if (playerLayout) { paintPlayerPath(g); return; }
        if (entrySetupVisible()) { paintEntrySetup(g); return; }
        const auto r = route();
        // The system instructions describe the intended connection, including
        // the first visit before an input has been selected. Selection changes
        // must not turn this into the separate manual-player workflow.
        const bool systemRelay = systemInstructions;
        const bool firstWiring = firstSystemWiring();
        const bool inputError = r != Route::nativeInput && !source.id.empty() && !inputFormat.supported;
        g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
        // Title, then scope. Scope buttons only switch which instructions are shown.
        text(g, "YourRack / LISTENING PATH", 34, 24, 752, 16, 11, hifi::muted);
        text(g, u("系统声音接线"), 34, 42, 752, 34, 27);
        text(g, u(entryHelpVisible ? nativeInputRoute() ? "当前使用声卡输入；按下方说明核对这一路的硬件接线。"
                : showNewEntryFirst ? "未找到已识别的入口。已有其他虚拟设备可返回接线手动选择。"
                                    : "虚拟入口有不同接法；下方按现有设备选择一种。"
            : stale ? "设备读数保留为配置快照；接入和恢复操作在主控。"
            : "照下面三步接线；此页提供说明，接入需由你主动选择。"), 34, 80, 752, 20, 13, stale ? hifi::ink : hifi::muted);
        text(g, u("选接线说明"), 34, 112, 108, 20, 13);
        text(g, u(systemInstructions ? "由主控接入 Windows 常规／媒体输出；单独指定设备的应用需各自修改。"
            : "只改这个播放器的输出；Windows 默认输出保持不变。"), 34, 142, 752, 18, 12, hifi::muted);
        text(g, u(stale ? "配置快照 · 处理期间保留，不是实时信号" : "配置快照 · 所选配置，不是实时信号"), 34, 168, 554, 16, 11, hifi::muted);
        text(g, u("铜线 / YourRack 处理区"), 642, 168, 144, 16, 10, hifi::copper.withMultipliedSaturation(.5f));
        drawRoute(g, r);
        if (!findNewInput.isVisible()) text(g, entryHelpVisible ? u(nativeInputRoute() ? "这一路使用声卡输入，不需要改选虚拟线缆；硬件路由仍需核对。"
                : "三种情况任选其一；不需要同时安装多种虚拟入口。")
            : r == Route::nativeInput ? u("按厂商说明核对播放总线到 ASIO 输入的路由；不要把处理输出回送输入。")
            : r == Route::render ? u(systemInstructions ? "Windows 和 YourRack 选同一播放设备；请确认它是虚拟设备。"
                : "播放器和 YourRack 选同一播放设备；请确认它是虚拟设备。")
            : r == Route::capture ? u(capturePlayback.isNotEmpty()
                ? "把声音送到图中第一个设备，YourRack 从第二个设备接收。"
                : "声音送到线缆播放端，YourRack 从配对的录音端接收；配对需按驱动说明核对。")
            : firstWiring ? u(detailsVisible ? "收起接线细节后，可选择输入与输出。" : "先点「选择输入与输出」，打开系统接线。")
            : u("先回主控「输入」选择虚拟入口。"), 34, 330, 752, 18, 12, firstWiring && !entryHelpVisible ? hifi::ink : hifi::muted);

        const juce::String titles[3] = {
            u(firstWiring ? "选择系统声音入口" : r == Route::nativeInput ? "核对播放总线与 ASIO 输入" : "选择输入与输出，核对虚拟入口"),
            firstWiring ? u("核对耳机或音箱") : systemRelay ? u("回主控准备低音量配置") : u("回主控低音量启动 YourRack"),
            firstWiring ? u("确认接通后试听") : systemRelay ? u("回主控接入系统输出") : u("启动后，再切换播放器输出") };
        const auto details = instructionDetails();
        if (!detailsVisible && !entryHelpVisible) for (int i = 0; i < 3; ++i)
        {
            const int y = rowTop(i), textWidth = i == 1 ? 690 : 488;
            g.setColour(hifi::ink.withAlpha(.025f));
            g.fillRect(juce::Rectangle<int>(34, y, getWidth() - 68, 66));
            g.setColour(hifi::muted.withAlpha(.25f));
            g.drawHorizontalLine(y + 65, 34.0f, float(getWidth() - 34));
            text(g, "0" + juce::String(i + 1), 44, y + 8, 32, 36, 23, hifi::accent);
            text(g, titles[i], 82, y + 9, textWidth, 22, 15);
            wrapped(g, details[size_t(i)], {82, y + 33, textWidth, 30}, 12.0f, hifi::muted);
        }
        if (entryHelpVisible)
        {
            const juce::String helpTitles[3] = {
                u(nativeInputRoute() ? "Windows 播放总线" : "已有虚拟播放端 · 同一端回采"),
                u(nativeInputRoute() ? "声卡输入路由" : "已有虚拟线缆 · 两端配对"),
                u(nativeInputRoute() ? "独立 ASIO 输出"
                    : checkExistingEntry ? "检查已安装的系统声音入口"
                    : showNewEntryFirst ? "未找到已识别的系统声音入口" : "尚无可用虚拟入口")};
            const juce::String helpText[3] = {
                nativeInputRoute() ? u("将系统或播放器声音送到：") + nativePlaybackName()
                    : u("例：已安装的 FxSound。输入选该虚拟播放端，输出选独立 DAC；无需运行 FxSound 应用。核对其他转发器，避免重复播放。"),
                u(nativeInputRoute() ? "按厂商说明将该播放总线送到所选 ASIO 输入。名称、查询成功或此图连线都不证明硬件通路已接通。"
                    : "例：Windows 送入 CABLE Input，YourRack 输入选对应的 CABLE Output。多条线缆要核对同一对设备。"),
                u(nativeInputRoute() ? "输入与输出使用同一驱动。选择耳机／音箱输出对，不要把处理输出送回所选输入，避免反馈。"
                    : checkExistingEntry ? "打开声音面板，在播放和录制列表显示禁用设备，检查虚拟入口及配对端。然后点「重新查找入口」。"
                    : showNewEntryFirst ? "按厂商说明完成安装后，回到这里点「查找新入口」。"
                                        : "可按厂商说明添加虚拟入口。安装完成后，回到 YourRack 点「刷新配置」，再从 INPUT 查找。")};
            for (int i = 0; i < 3; ++i)
            {
                const int option = showNewEntryFirst && !nativeInputRoute() ? (i + 2) % 3 : i;
                const int y = rowTop(i), width = option == 2 ? 488 : 690;
                text(g, juce::String::charToString(juce::juce_wchar('A' + i)), 44, y + 8, 32, 36, 23, hifi::accent);
                text(g, helpTitles[option], 82, y + 9, width, 22, 15);
                wrapped(g, helpText[option], {82, y + 33, width, 30}, 12.0f, hifi::muted);
                g.setColour(hifi::muted.withAlpha(.25f));
                g.drawHorizontalLine(y + 65, 34.0f, float(getWidth() - 34));
            }
        }

        hifi::inset(g, {34, 586, getWidth() - 68, 72});
        text(g, u("恢复直接听"), 50, 593, 525, 22, 15, hifi::ink);
        wrapped(g, recoveryAdvice(), {50, 620, getWidth() - 100, 32}, 12.5f, hifi::muted);
        if (detailsVisible) text(g, u("接线细节 · 所选配置"), 50, 358, 720, 22, 14);
        juce::StringArray notes;
        if (entryHelpVisible)
            notes.add(u(nativeInputRoute() ? "此处保留已选声卡输入；没有打开厂商面板、查询驱动或修改硬件路由。"
                : "声卡的独立数字回环也可作输入；先按厂商说明核对接线，避免把输出回送输入。"));
        else if (!detailsVisible)
        {
            notes.add(nativeInputRoute() ? u("没声音？核对播放总线 → 厂商输入路由 → ASIO 输入对 → 独立输出对。")
                : InputFormatGuidance::needsStereo(inputFormat)
                ? InputFormatGuidance::summary(inputFormat) + u(" · 打开声音面板调整后刷新。")
                : u(inputError ? "入口格式查询失败 · 展开接线细节查看原因。"
                    : "没声音？检查播放器输出 → YourRack 已启动且未静音 → 实际耳机／音箱。"));
        }
        else if (r == Route::nativeInput)
        {
            notes.add(u("Windows 播放总线：") + nativePlaybackName());
            notes.add(u("播放总线到 ASIO 输入的硬件路由需按厂商说明核对；不会按名称推断。"));
            notes.add(u("不要将处理输出回送所选输入，避免形成反馈。"));
        }
        else if (r == Route::render)
        {
            notes.add(u("此入口应是虚拟设备：普通物理输出的 loopback 会保留原声，造成重复播放。"));
            notes.add(u("播放器直接选 DAC 会绕过 YourRack；播放器独占此入口不适用于共享 loopback。"));
            notes.add(u("本机 CABLE 接收端曾中断，播放端回采曾出现旧声音；两种接法均需分别验证。"));
        }
        else if (r == Route::capture)
        {
            notes.add(u("录音列表也含麦克风；处理系统声音时应选虚拟驱动的接收端。"));
            notes.add(u("YourRack 不会按名称推断对应播放端；格式查询不证明配对正确。"));
            notes.add(u("示例，仅适用于 VB-CABLE：播放器选 CABLE Input，YourRack 选 CABLE Output。"));
        }
        else
        {
            notes.add(u("入口有两类：虚拟播放端（YourRack 回采同一设备）或虚拟线缆接收端（两端不同）。"));
            notes.add(u("未安装可用虚拟入口时，需先完成驱动安装。"));
        }
        if (detailsVisible)
        {
            notes.insert(0, sourceSummary()); notes.insert(1, outputSummary());
            notes.add(u(asio ? "ASIO 驱动和 Windows 恢复输出分别选择；名称不证明属于同一硬件。"
                : "共享 / 独占 / RAW 只决定听音设备的使用方式；不会改变接入范围。"));
            notes.add(u(nativeInputRoute() ? "APO 接法当前不可用；当前使用声卡原生输入，不是 Windows 共享回采。"
                : "APO 接法当前不可用；入口仍共享接收。"));
        }
        for (int i = 0; i < notes.size(); ++i)
        {
            const int y = detailsVisible ? 388 + i * 26 : 666 + i * 22;
            const bool alert = !detailsVisible && !entryHelpVisible && inputError && i == 0;
            g.setColour(hifi::muted.withAlpha(.45f)); g.fillRect(juce::Rectangle<int>(50, y + 8, 9, 1));
            text(g, notes[i], 68, y, getWidth() - 118, 18, 12, alert ? hifi::ink : hifi::muted);
        }

        hifi::inset(g, {34, 694, getWidth() - 68, 46});
        text(g, u("当前控制阶段：") + status, 50, 698, getWidth() - 100, 18, 12, hifi::accent);
        text(g, launchErrorMessage.isNotEmpty() ? launchErrorMessage
            : u("查询通过不证明声音已接通；本页只提供说明，不修改默认设备或开始播放。"), 50, 720, getWidth() - 100, 16, 11, hifi::muted);
    }
    juce::String screenshot(const juce::File& file)
    {
        file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()) return "Cannot create connection guide screenshot.";
        juce::PNGImageFormat png;
        return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write connection guide screenshot.";
    }
private:
    friend class SystemControlView;
    // A reading must be current at the tap. The envelope can hold a peak
    // after the source stops or the master is muted. Never light a pilot or
    // imply that audio is reaching a physical speaker from that hold.
    struct PathMeter final : juce::Component
    {
        enum class State { waiting, silent, muted, faint, signal, over };
        State state = State::waiting;
        hifi::MeterLadderCells cells;
        float level = 0;
        static constexpr int lampWidth = 8, scaleWidth = 164;
        static juce::Rectangle<int> well() { return {0, 0, lampWidth, scaleWidth}; }
        explicit PathMeter(const char* name)
        {
            setOpaque(true);
            setInterceptsMouseClicks(false, false);
            setTitle(u(name));
            setDescription(caption());
        }
        juce::String caption() const
        {
            switch (state)
            {
                case State::silent: return u("暂无信号");
                case State::muted:  return u("已静音");
                case State::faint:  return u("微弱信号");
                case State::signal: return u("有信号");
                case State::over:   return u("超量程");
                default:           return u("等待读数");
            }
        }
        void update(float raw, float envelope, bool current, bool muted = false)
        {
            const bool valid = current && std::isfinite(raw) && raw >= 0.f;
            const auto next = !valid ? State::waiting : muted ? State::muted : raw == 0.f ? State::silent
                : hifi::subscaleSignal(raw) ? State::faint : raw > 1.f ? State::over : State::signal;
            const float peak = valid && !muted && raw > 0.f ? (std::isfinite(envelope) ? std::max(raw, envelope) : raw) : 0.f;
            const auto lamps = hifi::meterLadderCells(well(), peak, valid);
            if (state == next && cells == lamps) return;
            if (state != next)
            {
                state = next;
                setDescription(caption());
            }
            level = peak;
            cells = lamps;
            repaint();
        }
        void paint(juce::Graphics& g) override
        {
            g.fillAll(juce::Colour(0xff0b0e0e));
            const auto colour = state == State::muted ? hifi::copper
                : state == State::over ? hifi::signalLevelColour(1.f)
                : state == State::signal ? hifi::signalLevelColour(-30.f)
                : state == State::faint ? hifi::subscaleInk() : hifi::muted;
            hifi::screenText(g, caption(), {2, 0, 66, getHeight()}, 12.f, colour, juce::Justification::centred);
            if (state == State::faint) hifi::screenBar(g, {69.f, 6.f, 3.f, 6.f}, colour);
            // Turn the existing -60..0 dBFS ladder on its side, retaining the
            // full-scale separator and the same colour thresholds as the faders.
            g.addTransform(juce::AffineTransform(0, -1, 76 + scaleWidth, 1, 0, 5));
            hifi::meterLadder(g, well(), level, cells.available);
        }
    } inputMeter{"机架输入电平"}, outputMeter{"机架输出电平"};
    juce::String playerPathSummary() const
    {
        if (!playerPlayback) return {};
        const auto& p = *playerPlayback;
        if (p.feedsRack())
        {
            auto line = u("机架输入为 ") + juce::String(source.name.c_str()) + u("，输出到 ") + juce::String(output.name.c_str())
                + u("。") + defaultRouteText(true);
            if (p.stop)
            {
                const auto& stop = *p.stop;
                line += stop.media.isEmpty() ? u("原播放设备为 ") + stop.console + u("。")
                    : u("原常规输出为 ") + stop.console + u("，原媒体输出为 ") + stop.media + u("。");
                line += stopPlanText() + stopPlanWarning();
            }
            else line += u("停止处理不会自动切换 Windows 播放设备。");
            return line + u("这里只显示接线，不识别正在播放的应用。");
        }
        const auto chosen = p.playerOnly() ? p.playerEntry : juce::String(source.name.c_str());
        return u("播放器输出选 ") + chosen + u("（共享）。")
            + (p.viaReceiver ? u("机架接收端为 ") + juce::String(source.name.c_str()) + u("。") : juce::String())
            + u("机架输出到 ")
            + juce::String(output.name.c_str()) + (p.media.isEmpty() ? u("。Windows 默认播放到 ") + p.windows
                : u("。Windows 常规播放到 ") + p.windows + u("，媒体播放到 ") + p.media)
            + u("。这里只显示接线，不识别正在播放的应用。");
    }
    juce::String defaultRouteText(bool nameDestination = false) const
    {
        const auto& p = *playerPlayback;
        if (p.viaReceiver && !p.stop && !nameDestination)
            return u("机架从左侧接收端获取声音。");
        if (p.viaReceiver || p.stop) return u("Windows 默认播放 → ") + p.windows + (nameDestination ? u("。") : juce::String());
        if (p.consoleToInput && p.mediaToInput) return u("Windows 默认播放已指向机架输入。");
        if (nameDestination && p.consoleToInput) return u("Windows 常规播放指向机架输入。媒体播放到 ") + p.media + u("。");
        if (nameDestination) return u("Windows 媒体播放指向机架输入。常规播放到 ") + p.windows + u("。");
        if (p.consoleToInput) return u("Windows 常规播放指向机架输入。媒体播放另有去向。");
        return u("Windows 媒体播放指向机架输入。常规播放另有去向。");
    }
    juce::String stopPlanText() const
    {
        return u(playerPlayback->stop->retainInput ? "保留当前入口，跟随 Windows 默认播放的应用可能无声。"
            : "尝试恢复原播放设备。请先调低耳机或音箱的音量。");
    }
    juce::String stopPlanWarning() const
    {
        return u(playerPlayback->stop->retainInput ? "需要直听时，先调低设备音量，再在系统输出页选择「恢复直出」。"
            : "直听会绕过机架主音量，声音可能更响。原设备离线时请在 Windows 中核对输出。");
    }
    void paintPlayerPath(juce::Graphics& g) const
    {
        const auto& p = *playerPlayback;
        g.fillAll(hifi::base);
        hifi::chassis(g, getLocalBounds().reduced(8));
        hifi::screenText(g, u("机架运行中"), {564, 22, 222, 30}, 14, juce::Colour(0xffa6cead), juce::Justification::centredRight);
        const auto plate = [&](int x, int width, const juce::String& title, const juce::String& value, juce::Colour colour)
        {
            const juce::Rectangle<int> box(x, 66, width, 114);
            hifi::rackFace(g, box, hifi::RackRole::lane);
            hifi::glowText(g, title, {x+6, 74, width-12, 23}, juce::Font(juce::FontOptions(14.f)), hifi::ink, juce::Justification::centred);
            const juce::Rectangle<int> screen(x+11, 101, width-22, 50);
            hifi::lacquerGlass(g, screen.toFloat(), 3);
            hifi::screenText(g, value, screen.reduced(6, 3), 16.f, colour, juce::Justification::centred, 2);
        };
        const auto copper = juce::Colour(0xffe9bd8b);
        const bool separateReceiver = p.viaReceiver && p.playerOnly();
        plate(28, 296, u(!p.feedsRack() ? "播放器中选择 · 共享模式" : p.viaReceiver ? "机架输入 · 接收端" : "机架输入 · 回采"),
            separateReceiver ? p.playerEntry : juce::String(source.name.c_str()), copper);
        plate(348, 124, u("效果架"), "YourRack", hifi::ink);
        plate(496, 296, u(p.exclusive ? "机架输出 · 独占" : p.sharedRaw ? "机架输出 · 共享 RAW" : "机架输出 · 共享"),
              juce::String(output.name.c_str()), copper);
        for (const float x : {306.f, 454.f})
        {
            juce::Path cord;
            cord.startNewSubPath(x, 165);
            cord.cubicTo(x + 1, 206, x + 59, 206, x + 60, 165);
            hifi::audioJack(g, {x, 165}, 9, true);
            hifi::audioJack(g, {x + 60, 165}, 9, true);
            hifi::patchCable(g, cord, 5.f);
            juce::Path head;
            head.addTriangle(x+26, 118, x+34, 124, x+26, 130);
            g.setColour(hifi::copper); g.fillPath(head);
        }
        text(g, p.feedsRack() ? defaultRouteText() : u("在播放器里选左侧设备，或在 Windows 中为该应用单独设置输出。"),
             32, 205, 553, 20, 14);
        text(g, separateReceiver ? u("机架接收端 · ") + juce::String(source.name.c_str())
                : u(p.viaReceiver && !p.stop ? "单独设置播放器输出时，选下方播放端，不要选接收端。"
                : p.viaReceiver ? "播放器使用上面的播放端，机架从左侧接收端获取信号。"
                : p.feedsRack() ? "播放器若单独指定了其他设备，声音可能绕过机架。"
                                 : "先核对虚拟输入。普通扬声器回采可能让原声和处理声同时播放。"),
             32, 225, 553, 17, 12, hifi::muted);
        hifi::inset(g, {28, 252, 764, 60});
        const auto destination = [&](const char* label, const juce::String& name, int y)
        {
            hifi::screenLabel(g, u(label), {42, y, 156, 22}, 13, hifi::accent);
            hifi::screenLabel(g, name, {204, y, 570, 22}, 14, hifi::ink);
        };
        if (p.stop)
        {
            const auto& stop = *p.stop;
            if (stop.media.isEmpty())
            {
                destination("原播放设备", stop.console, 258);
                text(g, u("接入前，Windows 常规和媒体使用同一设备。"), 42, 282, 730, 19, 12, hifi::muted);
            }
            else
            {
                destination("原常规输出", stop.console, 258);
                destination("原媒体输出", stop.media, 283);
            }
            text(g, u("停止处理后"), 32, 323, 104, 21, 14, copper);
            text(g, stopPlanText(), 145, 323, 638, 21, 14);
            text(g, launchErrorMessage.isNotEmpty() ? launchErrorMessage : stopPlanWarning(),
                 145, 346, 638, 18, 12, launchErrorMessage.isNotEmpty() ? copper : hifi::muted);
            return;
        }
        if (p.media.isEmpty())
        {
            destination(p.viaReceiver && !separateReceiver ? "配对播放端" : "Windows 默认播放", p.windows, 258);
            text(g, u(p.viaReceiver && !separateReceiver ? "常规和媒体都使用这个播放端。" :
                     p.feedsRack() ? "常规和媒体都使用上方输入。" : "跟随默认设备的应用未选择上方输入。"),
                 42, 282, 730, 19, 12, hifi::muted);
        }
        else
        {
            destination("Windows 常规", p.windows, 258);
            destination("Windows 媒体", p.media, 283);
        }
        text(g, u("恢复直听"), 32, 323, 104, 21, 14, copper);
        text(g, u(p.feedsRack() ? "先调低设备音量，停止处理后在 Windows 中改选耳机或音箱。"
            : p.holdsDefault ? "调低设备音量。播放器改回默认，停止处理后会释放独占设备。"
            : "先调低设备音量，把播放器改回默认输出，再停止处理。"), 131, 323, 652, 21, 14);
        text(g, launchErrorMessage.isNotEmpty() ? launchErrorMessage
            : u(p.feedsRack() ? "停止处理不会自动切换播放设备。直听时音量可能更大。" : "直听会绕过机架主音量，声音可能更响。"),
            131, 346, 652, 18, 12, launchErrorMessage.isNotEmpty() ? copper : hifi::muted);
    }
    void paintEntrySetup(juce::Graphics& g)
    {
        g.fillAll(hifi::base);
        hifi::machineShell(g, getLocalBounds().reduced(2), hifi::MachineFinish::pewter, float(getHeight()));
        const juce::Colour dark(0xff232926), legend(0xff424941);
        const int right = getWidth() - 62;
        const auto seam = [&](int x, int y)
        {
            g.setColour(dark.withAlpha(.32f)); g.drawHorizontalLine(y, float(x), float(right));
            g.setColour(juce::Colours::white.withAlpha(.65f)); g.drawHorizontalLine(y + 1, float(x), float(right));
        };
        text(g, u(checkExistingEntry ? "检查系统声音入口" : "添加系统声音入口"), 62, 15, 222, 33, 21, dark);
        seam(257, 31);
        const auto step = [&](int y, const char* number, const char* title, const char* detail)
        {
            const juce::Rectangle<int> tag{62, y + 6, 46, 42};
            hifi::lacquerGlass(g, tag.toFloat());
            hifi::screenText(g, number, tag, 17.f, hifi::copper, juce::Justification::centred);
            text(g, u(title), 126, y - 1, right - 410, 27, 17, dark);
            wrapped(g, u(detail), {126, y + 31, right - 410, 39}, 14.f, legend);
        };
        step(74, "01", checkExistingEntry ? "检查已安装的虚拟设备" : "选择一种虚拟音频设备",
            checkExistingEntry ? "已识别到驱动。请检查播放端是否启用，使用虚拟线缆时也要检查录制端。"
                               : "未识别到可用入口。若尚未安装，任选右侧一个官网，按厂商说明安装。");
        seam(62, 151);
        step(170, "02", checkExistingEntry ? "确认设备已启用后重新查找" : "安装后回到这里查找入口",
            "只刷新设备列表。选择入口后，再确认听音设备。");
        const juce::Rectangle<int> path{62, 252, right - 62, getHeight() - 344};
        hifi::lacquerGlass(g, path.toFloat());
        if (launchErrorMessage.isNotEmpty())
            wrapped(g, launchErrorMessage, path.reduced(20, 12), 15.f, hifi::copper);
        else
        {
            const std::array<const char*, 4> names{"Windows 声音", "虚拟入口", "YourRack", "耳机 / 音箱"};
            const auto tracer = path.reduced(12, 0).withSizeKeepingCentre(path.getWidth() - 24, 36);
            for (int i = 0; i < 4; ++i)
            {
                const int x0 = tracer.getX() + i * tracer.getWidth() / 4;
                const int x1 = tracer.getX() + (i + 1) * tracer.getWidth() / 4;
                const auto cell = juce::Rectangle<int>(x0, tracer.getY(), x1 - x0, tracer.getHeight()).reduced(15, 0);
                hifi::screenText(g, u(names[size_t(i)]), cell, 16.f, i == 1 ? hifi::copper : hifi::ink, juce::Justification::centred);
                if (i == 3) break;
                const auto x = float(x1), y = float(cell.getCentreY());
                juce::Path arrow;
                arrow.startNewSubPath(x - 11, y); arrow.lineTo(x + 8, y);
                arrow.startNewSubPath(x + 3, y - 5); arrow.lineTo(x + 8, y); arrow.lineTo(x + 3, y + 5);
                g.setColour(hifi::muted); g.strokePath(arrow, juce::PathStrokeType(1.5f));
            }
        }
        text(g, u("已安装其他虚拟设备？"), 62, manualInput.getY(), right - 304, manualInput.getHeight(), 15, dark);
    }
    std::array<juce::String, 3> instructionDetails() const
    {
        const auto r = route();
        if (firstSystemWiring()) return {
            u("在接线页核对虚拟入口。不清楚选哪个？可先看本页「虚拟入口说明」。"),
            u("输出选你正在用的耳机或音箱，先调低音量。"),
            u("按接线页提示确认接通 Windows 声音，再播放一首歌。") };
        if (nativeInputRoute()) return {
            u("在声卡控制面板将所选 Windows 播放总线送到这对 ASIO 输入；不要把处理输出回送输入。"),
            u("在主控核对同驱动输入与输出通道、采样率和 buffer，调低 MASTER；此图仅显示所选配置。"),
            u(systemInstructions ? "在「系统接线…」确认播放总线和恢复输出，再回主控按「启动处理」接入；硬件通路仍需验证。"
                : "YourRack 启动后，播放器输出选所选 Windows 播放总线；硬件路由仍按厂商配置核对。") };
        if (asio) return {
            u(r == Route::capture ? "输入选虚拟线缆接收端（例 CABLE Output）；声音送到其配对播放端（例 CABLE Input）。"
                : r == Route::render ? "输入选已核对的虚拟播放端并回采；Windows 或播放器把声音送到同一设备。"
                : "点「选择输入与输出」选择已安装的入口。尚无虚拟入口时，查看下方「虚拟入口说明」。"),
            u(systemInstructions ? "首次在 ASIO 手动接线中查询驱动，选择声道、采样率和缓冲，调低 MASTER；已保存的系统接线在启动时核验。"
                : "在设置中选 ASIO 手动接线，查询驱动并核对声道、采样率、缓冲；调低 MASTER 后仅启动处理。"),
            u(systemInstructions ? "在「系统接线…」选择系统接线，确认虚拟入口和 Windows 恢复输出，再按主电源接入。"
                : "确认 YourRack 运行后，播放器改到配对虚拟播放端；回采则选择与 YourRack 相同的入口。") };
        const bool hasPair = r == Route::capture && capturePlayback.isNotEmpty();
        return {
            hasPair ? u("沿用上图的配对播放端和接收端；在主控选择耳机／音箱输出。")
                : r == Route::capture ? u("YourRack 输入选线缆接收端、输出选耳机／音箱；例 CABLE Output 接收 CABLE Input。请核对配对。")
                : r == Route::render ? u("YourRack 输入应为虚拟播放设备，输出选耳机／音箱；实体播放回采会保留原声，造成重复。")
                : u("点「选择输入与输出」使用已有虚拟设备；尚无入口时查看下方「虚拟入口说明」。未选择不代表未安装。"),
            systemInstructions ? u("选“首次接通”和“共享输出”，准备听音配置、调低主音量；第 03 步会启动处理。")
                : u("调低主音量，选「共享输出」，点「只接播放器」。也可从输入菜单选「本次仅启动处理」。"),
            hasPair ? u(systemInstructions
                ? "按「启动处理」，核对上图的播放端；就绪后接入 Windows 常规／媒体输出。"
                : "YourRack 运行后，将播放器输出选为上图的第一个设备，保持共享。")
            : systemInstructions ? u(r == Route::none
                ? "选择好输入与输出后，按「启动处理」；核对并选择虚拟播放端，会启动处理并接管常规／媒体输出。"
                : r == Route::render
                ? "按「启动处理」，接入所选虚拟播放端；会启动处理，就绪后接管常规／媒体输出。指定其他设备的应用需单独修改。"
                : "按「启动处理」，选配对播放端（例 CABLE Input）；会启动处理，就绪后接管常规／媒体输出。指定其他设备的应用需单独修改。")
                : u(r == Route::capture ? "YourRack 未运行时切换会没声音。启动后，播放器选配对线缆播放端（例 CABLE Input），保持共享。"
                    : "YourRack 未运行时切换会没声音。启动后，播放器选已核对的虚拟播放端，保持共享。") };
    }
    juce::String recoveryAdvice() const
    {
        if (retainInputOnStop && (!asio || asio->system) && systemInstructions)
            return u("已选停止保留入口：停止／退出后入口仍保留，可能无声。需明确「恢复直出…」；直出绕过 MASTER，可能更响。");
        return u(systemInstructions ? "停止／退出会请求恢复本次原 Windows 常规／媒体输出；手动改过的播放器仍需自行改回。提示恢复上次输出时，先恢复再接入。"
            : "先把播放器输出改回耳机或音箱，再停止 YourRack。");
    }
    enum class Route { none, render, capture, nativeInput };
    bool nativeInputRoute() const { return asio && asio->nativeInput.has_value(); }
    juce::String nativeInputPair() const
    {
        const auto& input = *asio->nativeInput;
        auto text = "IN " + juce::String(juce::int64(input.left) + 1) + " / " + juce::String(juce::int64(input.right) + 1);
        if (input.queried && (input.leftName.isNotEmpty() || input.rightName.isNotEmpty()))
            text += u(" · ") + input.leftName + " / " + input.rightName;
        if (input.left == input.right) text += u(" · 输入对待核对");
        return text;
    }
    juce::String nativePlaybackName() const
    {
        const auto& input = *asio->nativeInput;
        return input.playbackAvailable ? input.playbackName
            : u(input.playbackSelected ? "已保存的播放总线不在当前设备快照中" : "尚未选择 Windows 播放总线");
    }
    Route route() const
    { return nativeInputRoute() ? Route::nativeInput : source.id.empty() ? Route::none
        : source.flow == EndpointFlow::capture ? Route::capture : Route::render; }
    std::array<juce::String,4> routeNames() const
    {
        const auto r = route();
        return { r == Route::nativeInput ? nativePlaybackName() : r == Route::render ? juce::String(source.name.c_str())
                : r == Route::capture ? (capturePlayback.isNotEmpty() ? capturePlayback : u("对应的虚拟播放端")) : u("选择入口后显示"),
            r == Route::nativeInput ? nativeInputPair() : r == Route::none ? u(firstSystemWiring() ? "待选虚拟入口" : "在主控选择入口") : juce::String(source.name.c_str()),
            u("串并联 · 混音 · 插件"),
            asio ? asio->driver.isNotEmpty() ? asio->driver : u("选择 ASIO 驱动")
                : output.id.empty() ? u("选择输出设备") : juce::String(output.name.c_str()) };
    }
    static int rowTop(int index) { return 358 + index * 74; }
    static juce::String u(const char* value) { return juce::String::fromUTF8(value); }
    static void text(juce::Graphics& g, const juce::String& value, int x, int y, int w, int h, float size, juce::Colour colour = hifi::ink)
    { hifi::label(g, value, {x, y, w, h}, size, colour); }
    // Bounded character wrapping; very long device names remain available in the guide tooltip.
    static void wrapped(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> area, float size, juce::Colour colour)
    {
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(area);
        for (float s = size;; s -= 0.5f)
        {
            juce::AttributedString string;
            string.append(value, juce::Font(juce::FontOptions(s)), colour);
            string.setWordWrap(juce::AttributedString::byChar);
            string.setJustification(juce::Justification::topLeft);
            juce::TextLayout layout; layout.createLayout(string, (float) area.getWidth());
            if (layout.getHeight() <= (float) area.getHeight() || s <= 10.0f) { layout.draw(g, area.toFloat()); return; }
        }
    }
    bool firstSystemWiring() const { return systemInstructions && firstWiringAvailable; }
    void updateGuideActions()
    {
        const auto r = route();
        const bool first = firstSystemWiring();
        for (auto* button : {&playerScope, &systemScope})
            button->setTooltip(u(first ? "仅切换下方说明，不修改设备或开始播放。"
                : "仅切换下方说明，不修改设备或开始播放。回主控按「启动处理」；录音接收端需选择配对播放端，播放端回采接入所选输入。"));
        if (first != configure.isColourSpecified(juce::TextButton::buttonColourId))
        {
            configure.setDescription(first ? u("第一步，打开系统接线，选择声音入口和耳机或音箱。不会开始播放或更改默认设备。") : juce::String{});
            if (first)
            {
                configure.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff59482e));
                configure.setColour(juce::TextButton::textColourOffId, hifi::ink);
            }
            else
            {
                configure.removeColour(juce::TextButton::buttonColourId);
                configure.removeColour(juce::TextButton::textColourOffId);
            }
        }
        configure.setTooltip(u(asio ? "返回现有声音设置，选择输入和 ASIO 驱动；这里只导航，不查询驱动、启动处理或改变默认输出。"
            : "打开现有系统接线面板，选择输入、配对播放端和耳机／DAC；这里只导航，不准备配置、启动处理或改变默认输出。"));
        settings.setButtonText(u("Windows 声音面板"));
        entryHelp.setTooltip(u(nativeInputRoute() ? "查看当前声卡输入路由的核对方法；保留原输入，不安装虚拟线缆。"
            : "查看已有虚拟播放端、线缆接收端和未安装入口时的接法；只切换说明。"));
        settings.setTooltip(u(r == Route::nativeInput ? "打开 Windows 声音面板核对所选播放总线；ASIO 输入与输出路由需在厂商面板中核对。这里只导航，不修改设备。"
            : r == Route::capture ? "打开 Windows 声音面板（mmsys.cpl）；在播放与录制页手动核对虚拟线缆两端，YourRack 不会自动配对。"
            : "打开 Windows 声音面板（mmsys.cpl）；手动核对虚拟入口的共享格式，不会自动改默认设备。"));
        apps.setButtonText(u(first ? "查看系统输出" : systemInstructions ? "返回主控接入" : "打开音量合成器"));
        apps.setTooltip(u(first ? "返回系统输出页，不启动声音或更改默认设备。"
            : systemInstructions ? "返回主控后，选择并核对输入、输出和听音配置，再按「启动处理」。此按钮只返回主控，不启动声音或更改默认设备；手动设置可用上方 Windows 声音面板。"
            : r == Route::nativeInput ? "打开 Windows 音量合成器，将播放器输出指向已选播放总线；硬件到 ASIO 输入的路由仍需按厂商说明核对。"
            : r == Route::capture ? "打开 Windows 音量合成器，可按应用指定输出；选接收端对应的虚拟播放端（与接收端不同）。也可在播放器自己的输出设置中选择。"
            : r == Route::render ? "打开 Windows 音量合成器，可按应用指定输出；选择 YourRack 所选的同一虚拟入口。也可在播放器自己的输出设置中选择。"
            : "打开 Windows 音量合成器，可按应用指定输出设备。也可在播放器自己的输出设置中选择。"));
    }
    void updateSectionVisibility()
    {
        const bool steps = !detailsVisible && !entryHelpVisible;
        const bool compact = steps && !systemInstructions && playerPlayback.has_value();
        const bool changed = playerLayout != compact;
        playerLayout = compact;
        inputMeter.setVisible(compact);
        outputMeter.setVisible(compact);
        if (!compact) clearPathMeters();
        apps.setVisible(steps);
        configure.setVisible(steps && !compact);
        const bool windowsEntryHelp = entryHelpVisible && !nativeInputRoute();
        settings.setVisible((steps && !compact) || (windowsEntryHelp && checkExistingEntry));
        driverLink.setVisible(windowsEntryHelp && !checkExistingEntry);
        fxSoundLink.setVisible(driverLink.isVisible());
        findNewInput.setVisible(windowsEntryHelp && showNewEntryFirst && bool(onFindNewInput));
        const bool setup = entrySetupVisible();
        manualInput.setVisible(setup && bool(manualInput.onClick));
        for (auto* button : {&playerScope, &systemScope, &entryHelp, &more}) button->setVisible(!setup);
        refresh.setVisible(!compact && !findNewInput.isVisible());
        more.setButtonText(u(detailsVisible ? "收起接线细节" : "展开接线细节"));
        entryHelp.setButtonText(u(entryHelpVisible ? "返回接入步骤" : nativeInputRoute() ? "声卡输入说明" : "虚拟入口说明"));
        if (compact)
        {
            apps.setDescription(playerPathSummary());
            playerScope.setButtonText(u(playerPlayback->feedsRack() ? "当前接线图" : "播放器接线"));
            for (auto* button : {&playerScope, &systemScope})
                button->setTooltip(u("仅切换接线说明，不会更改设备或声音。"));
        }
        if (changed)
        {
            back.setVisible(!compact && !setup);
            if (!compact) playerScope.setButtonText(u("只处理一个播放器"));
            systemScope.setButtonText(u(compact ? "Windows 接线说明" : "处理 Windows 默认输出"));
            if (!compact) apps.setDescription({});
            if (!setup) setSize(820, compact ? 432 : 810);
            if (onPlayerLayoutChanged) onPlayerLayoutChanged();
        }
        repaint();
    }
    void drawRoute(juce::Graphics& g, Route r) const
    {
        constexpr int w = 170, gap = 24, top = 190, h = 132;
        const bool hasSource = r != Route::none, hasOutput = asio ? asio->driver.isNotEmpty() : !output.id.empty();
        const juce::String tags[4] = { u(systemInstructions ? "Windows 默认输出" : "播放器输出"),
            u(r == Route::nativeInput ? "ASIO 输入" : "YourRack 接收"), u("YourRack 处理"), u(asio ? "ASIO 输出" : "耳机／音箱") };
        const auto names = routeNames();
        const juce::String feet[4] = {
            r == Route::nativeInput ? u("播放总线 · 硬件路由未验证") : r == Route::render ? u("播放端 · 共享模式")
                : r == Route::capture ? u(capturePlayback.isNotEmpty() ? "所选配对播放端" : "请选择配对播放端") : u("尚未选择"),
            r == Route::nativeInput ? u(asio->nativeInput->queried ? "所选通道 · 启动时核验" : "通道名称未查询")
                : r == Route::render ? u("与前一项输出相同") : r == Route::capture ? u("录音接收端 · 别选麦克风") : u("尚未选择"),
            u("处理链在主控编辑"),
            asio ? u("所选驱动 · 启动时核验") : !hasOutput ? u("实际硬件输出") : mode == 2 ? u("所选：独占输出") : mode == 3 ? u("所选：共享 RAW")
                : mode == 1 ? u("所选：共享输出") : u("输出模式待核对") };
        const bool known[4] = { r == Route::nativeInput ? asio->nativeInput->playbackAvailable
                : r == Route::render || (r == Route::capture && capturePlayback.isNotEmpty()),
            r == Route::nativeInput ? asio->nativeInput->queried : hasSource, true, hasOutput };
        auto name = [&](const juce::String& value, juce::Rectangle<int> area, juce::Colour colour)
        {
            juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(area);
            for (float size = 14.0f;; size -= .5f)
            {
                juce::AttributedString string;
                string.append(value, juce::Font(juce::FontOptions(size, juce::Font::bold)), colour);
                string.setWordWrap(juce::AttributedString::byChar);
                juce::TextLayout layout; layout.createLayout(string, float(area.getWidth()));
                if (layout.getHeight() <= float(area.getHeight()) || size <= 10.0f)
                { layout.draw(g, area.toFloat()); return; }
            }
        };
        auto port = [&](float x, float y)
        {
            // Engraved connection point: no lamp, interaction or activity state.
            g.setColour(juce::Colour(0xff080b0d)); g.fillEllipse(x - 5, y - 5, 10, 10);
            g.setColour(hifi::muted.withAlpha(.55f)); g.drawEllipse(x - 4, y - 4, 8, 8, 1);
            g.setColour(juce::Colour(0xff080b0d)); g.fillEllipse(x - 2, y - 2, 4, 4);
        };
        for (int i = 0; i < 4; ++i)
        {
            const int x = 34 + i * (w + gap);
            hifi::inset(g, {x, top, w, h});
            const auto cap = juce::Rectangle<float>(float(x + 4), float(top + 4), float(w - 8), 24);
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xff41494e), cap.getX(), cap.getY(),
                juce::Colour(0xff242c30), cap.getX(), cap.getBottom(), false));
            g.fillRoundedRectangle(cap, 3);
            g.setColour(hifi::ink.withAlpha(.15f));
            g.drawLine(cap.getX() + 4, cap.getY() + 1, cap.getRight() - 4, cap.getY() + 1, 1);
            text(g, tags[i], x + 12, top + 9, w - 24, 16, 11, hifi::accent);
            name(names[i], {x + 12, top + 34, w - 24, 58}, known[i] ? hifi::ink : hifi::muted);
            g.setColour(hifi::muted.withAlpha(.22f));
            g.drawLine(float(x + 12), float(top + 97), float(x + w - 12), float(top + 97), 1);
            wrapped(g, feet[i], {x + 12, top + 100, w - 24, 28}, 11.0f, hifi::muted);
            if (i == 3) break;
            const float x0 = float(x + w), x1 = float(x + w + gap), y = float(top + h / 2);
            // Copper identifies the YourRack processing segment, even while stopped.
            // The legend names that meaning; it never indicates successful flow.
            const auto groove = i == 1 ? hifi::copper.withMultipliedSaturation(.5f) : hifi::muted;
            if (i == 0 && r == Route::render)
            {   // Same endpoint: equals sign, not an arrow.
                g.setColour(hifi::muted);
                g.drawLine(x0 + 5, y - 3, x1 - 5, y - 3, 1.5f); g.drawLine(x0 + 5, y + 3, x1 - 5, y + 3, 1.5f);
                port(x0, y); port(x1, y);
                continue;
            }
            g.setColour(juce::Colours::black.withAlpha(.7f));
            g.drawLine(x0 + 4, y + 1, x1 - 4, y + 1, 4);
            g.setColour(groove);
            if (i == 0)
            {   // Pairing unknown or nothing selected: dashed link.
                const float dash[] = {3.0f, 3.0f};
                g.drawDashedLine({x0 + 5, y, x1 - 8, y}, dash, 2, 1.5f);
            }
            else g.drawLine(x0 + 5, y, x1 - 8, y, 1.5f);
            juce::Path head; head.addTriangle(x1 - 9, y - 3, x1 - 5, y, x1 - 9, y + 3); g.fillPath(head);
            port(x0, y); port(x1, y);
        }
    }
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    std::function<void()> onSystemControl, onFindNewInput;
    juce::TextButton settings{u("Windows 声音面板")}, apps{u("打开音量合成器")}, refresh{u("刷新配置")}, back{u("返回主控")}, more{u("展开接线细节")};
    juce::TextButton configure{u("选择输入与输出")}, entryHelp{u("虚拟入口说明")};
    juce::TextButton driverLink{u("VB-CABLE")}, fxSoundLink{u("FxSound 官网")};
    juce::TextButton findNewInput{u("查找新入口")};
    juce::TextButton manualInput{u("手动选择输入…")};
    bool checkExistingEntry = false;
    std::function<void()> configureRequested;
    juce::TextButton playerScope{u("只处理一个播放器")}, systemScope{u("处理 Windows 默认输出")};
    RenderEndpoint source, output;
    juce::String capturePlayback;
    InputOptions inputFormat;
    OutputOptions outputFormat;
    std::optional<AsioSelection> asio;
    std::optional<PlayerPlayback> playerPlayback;
    bool playerLayout = false;
    uint32_t rate = 0, period = 0;
    int mode = 1;
    juce::String status;
    juce::String launchErrorMessage;
    juce::String settingsNavigationTarget() const
    { return "control.exe"; }
    void openNavigation(const juce::String& target, const juce::String& args, const juce::String& failure)
    {
        launchErrorMessage = juce::Process::openDocument(target, args) ? juce::String() : failure;
        repaint();
    }
    bool stale = false, detailsVisible = false, entryHelpVisible = false, systemInstructions = false, retainInputOnStop = false;
    bool showNewEntryFirst = false;
    bool firstWiringAvailable = false;
};
}
