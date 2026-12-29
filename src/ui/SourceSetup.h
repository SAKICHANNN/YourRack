#pragma once
#include "PanelTooltip.h"
#include "HifiLookAndFeel.h"
#include "ConnectionGuide.h"
#include "transport/EndpointCatalog.h"
#include <functional>
#include <algorithm>
#include <cmath>

namespace aura
{
class SourceSetup final : public juce::Component
{
public:
    explicit SourceSetup(std::function<void()> refreshDevices) : refreshAction(std::move(refreshDevices))
    {
        setLookAndFeel(&theme);
        for (auto* button : {&settings, &refresh}) { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
        addChildComponent(outputModeRecovery);
        outputModeRecovery.setComponentID("busy-output-mode-settings");
        outputModeRecovery.setWantsKeyboardFocus(true);
        outputModeRecovery.setTooltip(u("打开 YourRack 的输出模式设置。查看设置时不会改变输出模式或重新启动处理。"));
        settings.setTooltip(u("播放设备 → 入口属性 → 高级，可选择共享格式；应用的输出设备也需指向入口。"));
        settings.onClick = [this]
        {
            launchError = !juce::Process::openDocument("control.exe", "mmsys.cpl"); repaint();
        };
        refresh.onClick = [this]
        {
            if (!refresh.isEnabled()) return;
            if (stale) { if (!canRefreshWhileRunning || canRefreshWhileRunning()) refreshAudioSessionLists(); return; }
            const auto safe = juce::Component::SafePointer<SourceSetup>(this);
            if (refreshAction) refreshAction();
            if (safe) safe->refreshSessionSnapshot();
        };
        addAndMakeVisible(sessionViewport);
        sessionViewport.setViewedComponent(&sessionRows, false);
        sessionViewport.setScrollBarsShown(true, false);
        addAndMakeVisible(inputSessionViewport);
        inputSessionViewport.setViewedComponent(&inputSessionRows, false);
        inputSessionViewport.setScrollBarsShown(true, false);
        setSize(820, 1275);
    }
    ~SourceSetup() override { setLookAndFeel(nullptr); }
    void update(const RenderEndpoint& input, const RenderEndpoint& target, const InputOptions& format,
                const DefaultRenderEndpoints& roles, const std::vector<RenderEndpoint>& devices,
                const juce::String& outputMode, uint32_t outputRate, bool deferred,
                const OutputOptions& queriedOutput, uint32_t requestedPeriod,
                const RenderEndpoint& recordedPlayback = {}, bool exclusiveReception = false, uint32_t inputFrames = 0,
                bool userSelectedPair = false, bool pcm24In32 = false, bool systemPair = false, bool liveSessionRefresh = false)
    {
        const bool wasStale = stale;
        const bool inputChanged = source.id != input.id || source.flow != input.flow;
        source = input; output = target; inputFormat = format; defaults = roles; endpoints = devices;
        pairedPlayback = {};
        // The caller supplies an explicit user choice or a previous lease,
        // never a device-name guess. Current lease provenance is not signal evidence.
        manualPair = userSelectedPair;
        currentPair = systemPair && !manualPair && source.flow == EndpointFlow::capture;
        auto same = [](const std::wstring& a, const std::wstring& b)
        { return !a.empty() && !b.empty() && juce::String(a.c_str()).equalsIgnoreCase(juce::String(b.c_str())); };
        if (source.flow == EndpointFlow::capture && !source.id.empty() && !output.id.empty()
            && recordedPlayback.flow == EndpointFlow::render && !recordedPlayback.id.empty()
            && !same(recordedPlayback.id, source.id) && !same(recordedPlayback.id, output.id))
            for (const auto& device : devices)
                if (device.flow == EndpointFlow::render && same(device.id, recordedPlayback.id))
                { pairedPlayback = device; break; }
        const auto playbackId = sessionInputId();
        if ((deferred && !wasStale) || inputChanged || inputAudioSessions.endpointId != playbackId
            || audioSessions.endpointId != output.id) sessionListsStale = deferred;
        if (audioSessions.endpointId != output.id)
        { audioSessions = {}; sessionRows.update(audioSessions); sessionViewport.setVisible(false); }
        // A deferred snapshot may survive for the same endpoint only. In
        // particular, do not label an old player's rows with a new capture pair.
        if (inputChanged || !same(inputAudioSessions.endpointId, playbackId))
        {
            inputAudioSessions = {}; inputSessionRows.update(inputAudioSessions);
            inputSessionViewport.setVisible(false);
        }
        settings.setTooltip(u(source.flow == EndpointFlow::capture
            ? pairedPlayback.id.empty()
                ? "录音设备 → 接收端属性 → 高级；系统声音需送到对应虚拟播放端，两个端点不同，配对须手动核对。"
                : currentPair ? "录音设备 → 接收端属性 → 高级；播放会话来自本次系统接入的播放端。"
                : manualPair ? "录音设备 → 接收端属性 → 高级；播放会话来自手动选择的播放端。"
                    : "录音设备 → 接收端属性 → 高级；播放会话来自下方标明的上次配对播放端。"
            : "播放设备 → 入口属性 → 高级，可选择共享格式；应用的输出设备也需指向入口。"));
        mode = outputMode; rate = outputRate; stale = deferred; refresh.setEnabled(!deferred || liveSessionRefresh);
        refresh.setButtonText(u(deferred ? "刷新程序列表" : "刷新设备信息"));
        refresh.setTooltip(u(deferred ? "只读刷新入口与DAC的程序列表及各程序会话音量、静音；设备、格式和设备主音量快照保持。声音继续处理，列表可能不完整。"
            : "刷新设备、格式、设备音量和程序会话音量、静音；不启动声音，也不修改音量。"));
        exclusiveInputRequest = exclusiveReception; inputPeriodRequest = inputFrames;
        inputPcm24In32Request = pcm24In32;
        outputFormat = queriedOutput; period = requestedPeriod;
        if (!deferred && (inputChanged || audioSessions.endpointId != output.id || inputVolume.endpointId != source.id
            || inputAudioSessions.endpointId != playbackId
            || wasStale || sessionRefreshRequested)) refreshSessionSnapshot();
        repaint();
    }
    // Presentation only: use the owner's existing driver/channel snapshot.
    void setNativeSelection(const std::optional<ConnectionGuide::AsioSelection>& selection)
    {
        const bool wasNative=nativeSelection.has_value();
        nativeSelection = selection && selection->nativeInput ? selection : std::nullopt;
        const bool native = nativeSelection.has_value();
        if (wasNative && !native && !stale) refreshSessionSnapshot();
        sessionViewport.setVisible(!native && audioSessions.available && !audioSessions.sessions.empty());
        inputSessionViewport.setVisible(!native && inputAudioSessions.available && !inputAudioSessions.sessions.empty());
        if (native)
        {
            settings.setTooltip(u("仅打开 Windows 播放设备设置；ASIO 通道及回送接线请在声卡控制面板核对。"));
            refresh.setEnabled(!stale);
            refresh.setButtonText(u("刷新设备信息"));
            refresh.setTooltip(u("停止时刷新设备信息；本页不把 Windows 程序会话当作 ASIO 输入或输出。"));
        }
        setSize(820,native ? 620 : 1275); resized(); repaint();
    }
    juce::String nativeBusText() const
    {
        const auto& n=*nativeSelection->nativeInput;
        return !n.playbackSelected ? u("未选择 Windows 播放总线") : !n.playbackAvailable
            ? u("所选 Windows 播放总线不可用") : n.playbackName;
    }
    juce::String nativeInputText() const
    {
        const auto& n=*nativeSelection->nativeInput;
        return "IN " + juce::String(n.left+1) + " / " + juce::String(n.right+1)
            + (n.queried ? u(" · ") + n.leftName + " / " + n.rightName : u(" · 未查询通道名称"));
    }
    void requestSessionRefresh() noexcept { sessionRefreshRequested = true; }
    std::function<void()> onPairPlayback;
    std::function<bool()> canRefreshWhileRunning;
    void refreshSessionSnapshot()
    {
        if (stale || nativeSelection) return;
        sessionRefreshRequested = false;
        // A capture ID itself never identifies playback sessions. Only an
        // explicitly recorded render endpoint is queried for capture input.
        if (!refreshAudioSessionLists()) return;
        inputVolume = source.id.empty() ? EndpointVolume{} : queryEndpointVolume(source.id, source.flow);
        outputVolume = output.id.empty() ? EndpointVolume{} : queryEndpointVolume(output.id);
        repaint();
    }
    bool refreshAudioSessionLists()
    {
        // Explicit message-thread metadata reads; never a device/format query,
        // endpoint-volume access, audio-client initialization or ASIO call.
        // Session master/mute are read from those same enumerated controls.
        const auto safe = juce::Component::SafePointer<SourceSetup>(this);
        const auto playbackId = sessionInputId(), outputId = output.id;
        auto incoming = playbackId.empty() ? EndpointAudioSessions{} : queryEndpointAudioSessions(playbackId);
        auto outgoing = outputId.empty() ? EndpointAudioSessions{} : queryEndpointAudioSessions(outputId);
        if (!safe || playbackId != sessionInputId() || outputId != output.id) return false;
        inputAudioSessions = std::move(incoming); audioSessions = std::move(outgoing);
        inputSessionRows.update(inputAudioSessions); sessionRows.update(audioSessions);
        inputSessionViewport.setVisible(inputAudioSessions.available && !inputAudioSessions.sessions.empty());
        sessionViewport.setVisible(audioSessions.available && !audioSessions.sessions.empty());
        sessionListsStale = false; repaint(); return true;
    }
    static juce::String volumeStatus(const EndpointVolume& volume)
    {
        if (volume.endpointId.empty()) return u("尚无音量快照");
        if (!volume.available) return u("读取失败 · HRESULT 0x")
            + juce::String::toHexString(uint32_t(volume.error)).paddedLeft('0', 8);
        return (volume.muted ? u("已静音 · ") : u("未静音 · "))
            + juce::String(volume.scalar * 100.0, 1) + "%"
            + (volume.decibelsAvailable ? u(" · ") + juce::String(volume.decibels, 1) + " dB" : u(" · dB 读数不可用"));
    }
    static juce::String volumeControlKind(const EndpointVolume& volume)
    {
        if (!volume.available) return u("设备音量与 YourRack 主音量分开调节");
        if (!volume.hardwareAvailable) return u("硬件音量 / 静音支持查询失败；独占下作用未知");
        return u("音量：") + ((volume.hardwareSupport & 1u) ? u("硬件") : u("软件"))
            + u("  /  静音：") + ((volume.hardwareSupport & 2u) ? u("硬件") : u("软件"));
    }
    static juce::String sessionState(const EndpointAudioSession& session)
    {
        if (session.error || session.state < 0 || session.state > 2) return u("状态未知");
        return session.state == 1 ? u("活动") : session.state == 0 ? u("非活动") : u("已过期");
    }
    static juce::String sessionName(const EndpointAudioSession& session)
    {
        auto name = session.systemSounds ? u("Windows 系统声音") : !session.processName.empty()
            ? juce::String(session.processName.c_str()).replaceCharacters("\r\n\t", "   ")
            : session.processError ? u("进程查询失败") : u("名称不可用");
        if (session.processId) name += u(" · PID ") + juce::String(session.processId);
        if (session.multipleProcesses) name += u(" · 多进程会话");
        return name;
    }
    static bool sessionVolumeKnown(const EndpointAudioSession& session)
    { return session.volumeAvailable && !session.volumeError && std::isfinite(session.volumeScalar)
        && session.volumeScalar >= 0 && session.volumeScalar <= 1; }
    static juce::String sessionVolumeText(const EndpointAudioSession& session)
    {
        const bool known = sessionVolumeKnown(session), muteKnown = session.muteAvailable && !session.muteError;
        const auto level = known ? juce::String(session.volumeScalar * 100, 1) + "%" : u("音量未报告");
        return muteKnown ? (session.muted ? u("静音 · ") + level : known ? u("音量 ") + level : level)
                         : level + u(" · 静音未知");
    }
    static juce::String sessionVolumeDetail(const EndpointAudioSession& session)
    {
        auto text = sessionVolumeText(session);
        if (session.muteAvailable && !session.muteError && !session.muted) text += u(" · 未静音");
        if (!sessionVolumeKnown(session)) text += session.volumeError ? u("\n音量未报告 · HRESULT 0x")
            + juce::String::toHexString(uint32_t(session.volumeError)).paddedLeft('0', 8) : u("\n音量未报告 · 没有有效读数");
        if (!session.muteAvailable || session.muteError) text += session.muteError ? u("\n静音状态未报告 · HRESULT 0x")
            + juce::String::toHexString(uint32_t(session.muteError)).paddedLeft('0', 8) : u("\n静音状态未报告");
        return text + u("\n只读 Windows 共享会话主音量；独占流不由此控制。100% 不代表完整声路单位增益或无损，程序内部、通道、系统策略和设备音量仍可能影响声音。");
    }
    static juce::String sessionSummary(const EndpointAudioSessions& sessions, bool deferred, bool input = false)
    {
        if (deferred) return u("处理 / 编辑期间暂缓查询 · ")
            + u(sessions.endpointId.empty() ? "尚无会话快照" : "保留上次结果");
        if (sessions.endpointId.empty()) return input ? u("选择入口后查看其音频会话") : u("选择 DAC 后查看其音频会话");
        if (!sessions.available) return u("会话查询失败 · HRESULT 0x")
            + juce::String::toHexString(uint32_t(sessions.error)).paddedLeft('0', 8);
        const auto active = std::count_if(sessions.sessions.begin(), sessions.sessions.end(),
            [](const EndpointAudioSession& item) { return item.state == 1 && !item.error; });
        return u("最近一次查询 · ") + juce::String(int(active)) + u(" 个活动会话 / ")
            + juce::String(int(sessions.sessions.size())) + u(" 个枚举结果")
            + (sessions.truncated ? u(" · 仅列出前128项") : juce::String());
    }
    static juce::String outputFormatStatus(const OutputOptions& format, uint32_t requestedRate, uint32_t requestedPeriod)
    {
        if (!requestedRate && format.raw && format.error)
            return u("RAW 查询失败 · HRESULT 0x") + juce::String::toHexString(uint32_t(format.error)).paddedLeft('0', 8);
        if (!requestedRate) return u("请选择输出采样率和 buffer");
        if (format.sampleRate != requestedRate) return u("所选采样率尚无支持查询结果");
        if (!format.supported)
            return format.error ? u("输出格式查询失败 · HRESULT 0x")
                + juce::String::toHexString(uint32_t(format.error)).paddedLeft('0', 8) : u("所选采样率尚无支持查询结果");
        auto text = u(format.raw ? "RAW 查询支持 · " : "查询支持 · ") + juce::String(format.floatingPoint ? "float " : "PCM ")
            + juce::String(format.validBits) + "/" + juce::String(format.containerBits) + " bit";
        if (requestedPeriod && std::find(format.periods.begin(), format.periods.end(), requestedPeriod) != format.periods.end())
            text += u(" · 请求 ") + juce::String(requestedPeriod) + u(" 帧 / ")
                + juce::String(requestedPeriod * 1000.0 / requestedRate, 2) + " ms";
        else text += u(" · 请选择可用 buffer");
        return text;
    }
    static juce::String roleStatus(const DefaultRenderEndpoint& role, const RenderEndpoint& input,
                                  const RenderEndpoint& target, const std::vector<RenderEndpoint>& devices)
    {
        if (role.available && !role.error && role.id.empty()) return u("默认设备未确认");
        if (!role.available || role.error || role.id.empty()) return role.error ? u("查询失败 · HRESULT 0x")
            + juce::String::toHexString(uint32_t(role.error)).paddedLeft('0', 8) : u("尚未查询");
        const juce::String id(role.id.c_str());
        if (!target.id.empty() && id.equalsIgnoreCase(juce::String(target.id.c_str()))) return u("直接指向所选 DAC");
        if (input.flow == EndpointFlow::render && !input.id.empty() && id.equalsIgnoreCase(juce::String(input.id.c_str()))) return u("指向所选入口");
        for (const auto& device : devices)
            if (device.flow == EndpointFlow::render && id.equalsIgnoreCase(juce::String(device.id.c_str())))
                return u("其他设备 · ") + juce::String(device.name.c_str());
        return u("其他设备 · 不在本次活动列表");
    }
    struct RoutingAdvice { juce::String title, action; };
    RoutingAdvice routingAdvice() const
    {
        if (stale) return {u("配置快照 · 处理 / 编辑期间暂缓查询"), u("运行时可手动刷新程序与会话音量；设备、格式和设备主音量在停止后刷新。")};
        if (source.id.empty()) return {u("下一步 / 选择音频入口"), u("选择虚拟播放端（“播放端入口 · 回采”），或虚拟线缆的录音接收端（例 CABLE Output）；输出另选实际 DAC。")};
        if (output.id.empty()) return {u("下一步 / 选择听音设备"), u("选择你实际使用的耳机、音箱或声卡。YourRack 会将处理后的声音送到这里。")};
        if (juce::String(source.id.c_str()).equalsIgnoreCase(juce::String(output.id.c_str())))
            return {u("入口与 DAC 是同一设备"), u("返回主控制页选择两个不同设备，避免将处理结果再次送回入口。")};
        if (InputFormatGuidance::needsStereo(inputFormat))
            return {InputFormatGuidance::summary(inputFormat), InputFormatGuidance::action(source.flow)};
        if (!inputFormat.supported) return exclusiveInputRequest
            ? RoutingAdvice{u("下一步 / 核对独占输入格式"), u("在听音配置 → 输入接收中选择支持的采样率和位深；当前请求保留，未更改 Windows 共享格式。")}
            : RoutingAdvice{u("下一步 / 检查入口共享格式"), u("打开 Windows 声音面板，检查入口属性的高级格式，然后刷新；查询失败时不能启动。")};
        if (!outputFormat.supported || outputFormat.sampleRate != rate || !period
            || std::find(outputFormat.periods.begin(), outputFormat.periods.end(), period) == outputFormat.periods.end())
            return {u("下一步 / 选择 DAC 支持的格式"), u("返回主控制页选择可用采样率和 buffer；独占请求是否成功仍需实际启动确认。")};
        if (source.flow == EndpointFlow::capture && pairedPlayback.id.empty())
            return currentPair
                ? RoutingAdvice{u("本次系统接入 / 播放端不可用"), u("本次播放端不在活动设备列表；核对设备与默认输出，停止后刷新，不改用手动配对。")}
                : RoutingAdvice{u("录音接收入口 / 对应播放端未配对"), u("点「配对播放端」选择对应的播放入口，再把播放器送到该端点。录音端不能设为默认播放设备。")};
        if (source.flow == EndpointFlow::capture)
        {
            const auto playbackName = juce::String(pairedPlayback.name.c_str());
            for (size_t i = 0; i < 2; ++i)
                if (!defaults[i].available || defaults[i].error || defaults[i].id.empty())
                    return {u(currentPair ? "本次系统接入 / 默认输出未确认" : manualPair ? "手动配对 / 默认输出未确认" : "上次接入配对 / 默认输出未确认"), u("配对播放端：") + playbackName
                        + u("。刷新后核对常规和媒体默认输出；配对记录不是当前声音覆盖证明。")};
            const bool routed = juce::String(defaults[0].id.c_str()).equalsIgnoreCase(juce::String(pairedPlayback.id.c_str()))
                && juce::String(defaults[1].id.c_str()).equalsIgnoreCase(juce::String(pairedPlayback.id.c_str()));
            return routed
                ? RoutingAdvice{u("常规 / 媒体指向配对播放端"), playbackName + u(" → ") + juce::String(source.name.c_str())
                    + u("；仍需核对实际输入电平。单独指定其他输出的应用可能绕过。")}
                : RoutingAdvice{u(currentPair ? "本次系统接入 / 默认输出已变化" : manualPair ? "手动配对 / 播放器输出入口" : "上次接入配对 / 等待接入"), u("配对播放端：") + playbackName
                    + u(currentPair ? "。当前默认输出与本次接入配置不同；核对 Windows 输出和输入电平。"
                        : "。播放器输出选择此端点；启动处理后核对输入电平。系统默认接入请在主控按「启动处理」。")};
        }
        juce::StringArray bypass, unknown;
        const std::array<const char*,2> names{"常规", "媒体"};
        for (size_t i=0;i<names.size();++i)
        {
            if (!defaults[i].available || defaults[i].error || defaults[i].id.empty()) unknown.add(u(names[i]));
            else if (!juce::String(defaults[i].id.c_str()).equalsIgnoreCase(juce::String(source.id.c_str()))) bypass.add(u(names[i]));
        }
        if (!unknown.isEmpty()) return {u("常规 / 媒体默认输出未确认"), unknown.joinIntoString(" / ")
            + u("：停止后刷新并核对。播放器也可单独选择入口；通讯默认设备无需改动。")};
        if (!bypass.isEmpty()) return {u("常规 / 媒体等待接入"), u("回主控按「启动处理」，就绪后接管常规／媒体。也可只把播放器输出选为此入口；通讯默认设备无需改动。")};
        return {u("常规 / 媒体已指向入口"), u("仍需核对实际输入电平；单独指定其他输出的应用可能绕过。通讯默认设备不在接入范围。")};
    }
    void resized() override
    {
        const int controlsY=nativeSelection ? 574 : 1231;
        settings.setBounds(34, controlsY, 190, 30); refresh.setBounds(238, controlsY, 152, 30);
        inputSessionViewport.setBounds(50, 669, 720, 96);
        inputSessionRows.setSize(700, juce::jmax(32, int(inputAudioSessions.sessions.size()) * 30));
        sessionViewport.setBounds(50, 852, 720, 96);
        outputModeRecovery.setBounds(594, 803, 176, 25);
        sessionRows.setSize(700, juce::jmax(32, int(audioSessions.sessions.size()) * 30));
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
        if (nativeSelection) { paintNative(g); return; }
        label(g, "YourRack / SYSTEM INSERT", 34, 25, 750, 18, 10, hifi::accent);
        label(g, u("系统接入"), 34, 53, 750, 34, 27);
        hifi::inset(g, {34, 107, 752, 98});
        label(g, source.flow == EndpointFlow::capture ? exclusiveInputRequest
            ? "01 / EXCLUSIVE PCM24 INPUT REQUEST" : "01 / SHARED CAPTURE INPUT"
            : "01 / SHARED LOOPBACK INPUT", 50, 116, 720, 18, 10, hifi::accent);
        label(g, source.id.empty() ? u("尚未选择音频入口") : juce::String(source.name.c_str()), 50, 138, 720, 25, 17);
        const auto format = source.id.empty() ? u("在主控制页选择入口") : InputFormatGuidance::needsStereo(inputFormat)
            ? InputFormatGuidance::summary(inputFormat) : inputFormat.supported
            ? juce::String(inputFormat.sampleRate / 1000.0, 1) + u(" kHz · ") + juce::String(inputFormat.channels)
                + u(" ch · ") + (inputFormat.floatingPoint ? "float " : "PCM ") + juce::String(inputFormat.validBits)
                + "/" + juce::String(inputFormat.containerBits) + u(" bit")
                + InputFormatGuidance::conversionSuffix(inputFormat)
            : u("入口格式读取失败 · HRESULT 0x") + juce::String::toHexString(uint32_t(inputFormat.error)).paddedLeft('0', 8);
        label(g, exclusiveInputRequest
            ? u(inputPcm24In32Request ? "独占请求 · PCM24 / 32 · " : "独占请求 · PCM24 / 24 · ") + (inputFormat.sampleRate ? juce::String(inputFormat.sampleRate) + " Hz" : "-- Hz")
                + (inputPeriodRequest ? u(" · ") + juce::String(inputPeriodRequest) + u(" 帧 buffer") : u(" · 设备默认 buffer"))
            : u("共享混音 · ") + format, 50, 168, 720, 18, 12, hifi::muted);
        const auto& device = inputFormat.deviceFormat;
        const auto deviceText = source.id.empty() ? juce::String("--") : device.available
            ? juce::String(device.sampleRate / 1000.0, 1) + u(" kHz · ") + juce::String(device.channels)
                + u(" ch · ") + (device.floatingPoint ? "float " : "PCM ") + juce::String(device.validBits)
                + "/" + juce::String(device.containerBits) + u(" bit")
            : device.error ? u("未知 · HRESULT 0x") + juce::String::toHexString(uint32_t(device.error)).paddedLeft('0', 8)
                : u("未取得格式");
        label(g, u("Windows 设备 · ") + deviceText, 50, 190, 720, 14, 11, hifi::muted);
        hifi::inset(g, {34, 212, 752, 88});
        label(g, "02 / DSP  >  PHYSICAL OUTPUT", 50, 221, 720, 18, 10, hifi::accent);
        label(g, output.id.empty() ? u("尚未选择耳机 / 扬声器 DAC") : juce::String(output.name.c_str()) + u(" · ") + mode
            + (rate ? u(" · ") + juce::String(rate / 1000.0, 1) + " kHz" : juce::String()), 50, 247, 720, 23, 15);
        label(g, output.id.empty() ? u("在主控制页选择物理输出") : outputFormatStatus(outputFormat, rate, period),
            50, 275, 720, 16, 11, hifi::muted);
        hifi::inset(g, {34, 309, 752, 76});
        label(g, "SAMPLE RATE PATH / " + (stale ? u("保留的配置快照") : u("启动前配置")), 50, 317, 720, 18, 10, hifi::accent);
        const bool knownPath = !source.id.empty() && !output.id.empty() && inputFormat.supported
            && inputFormat.sampleRate && outputFormat.supported && outputFormat.sampleRate == rate && rate;
        label(g, knownPath ? juce::String(inputFormat.sampleRate / 1000.0, 1) + u(" kHz  入口  →  ")
                + juce::String(rate / 1000.0, 1) + u(" kHz  DSP / DAC") : u("选择入口和 DAC 的可用格式后显示转换路径"),
            50, 338, 720, 22, 15, knownPath ? hifi::accent : hifi::muted);
        label(g, knownPath ? inputFormat.sampleRate == rate
                ? u("同一标称采样率仍有异步时钟补偿；当前路线不承诺 bit-perfect。")
                : u(exclusiveInputRequest ? "入口请求独占 PCM24 并重采样；实际模式以启动结果为准。"
                    : "入口按共享格式捕获并重采样；提高 DAC 采样率不会恢复源中缺失的信息。")
            : u("仅显示所选配置；实际运行率与时钟补偿可在「信号与延迟」查看。"),
            50, 366, 720, 16, 11, hifi::muted);
        label(g, u(source.flow == EndpointFlow::capture ? currentPair
            ? "WINDOWS DEFAULTS / 输出角色 · 本次系统接入"
            : pairedPlayback.id.empty() ? "WINDOWS DEFAULTS / 输出角色 · 接收端配对未核验"
            : manualPair ? "WINDOWS DEFAULTS / 输出角色 · 手动选择的配对" : "WINDOWS DEFAULTS / 输出角色 · 上次接入配对" : "WINDOWS DEFAULTS / 输出角色"), 34, 397, 752, 20, 11, hifi::accent);
        const std::array<juce::String, 3> names{u("常规 / Console"), u("媒体 / Multimedia"), u("通信 / Communications")};
        for (size_t i = 0; i < defaults.size(); ++i)
        {
            const int y = 426 + int(i) * 52; hifi::inset(g, {34, y, 752, 42});
            label(g, names[i], 50, y + 12, 206, 22, 12, hifi::muted);
            auto role = roleStatus(defaults[i], pairedPlayback.id.empty() ? source : pairedPlayback, output, endpoints);
            if (!pairedPlayback.id.empty()) role = role.replace(u("所选入口"), u("配对播放端"));
            label(g, role, 264, y + 12, 506, 22, 13);
        }
        label(g, u("最近一次设备刷新 · ") + (stale ? u("处理 / 编辑期间暂缓刷新") : u("查询非实际启动 · 三种角色非同一时刻快照")), 34, 584, 752, 20, 11, hifi::muted);
        hifi::inset(g, {34, 614, 752, 173});
        label(g, source.flow == EndpointFlow::capture ? pairedPlayback.id.empty()
            ? (currentPair ? u("03 / 本次系统接入 · 播放端不可用") : juce::String("03 / RECORDING RECEIVER"))
            : u(currentPair ? "03 / 本次接入播放端 · " : "03 / 配对播放端 · ") + juce::String(pairedPlayback.name.c_str())
            : juce::String("03 / INPUT AUDIO SESSIONS"), 50, 623, 720, 18, 10, hifi::accent);
        label(g, source.flow == EndpointFlow::capture && pairedPlayback.id.empty()
            ? u(currentPair ? "本次播放端不在活动列表 · 会话快照已清除" : "录音接收端不查询播放会话 · 对应播放端尚未配对")
            : sessionSummary(inputAudioSessions, sessionListsStale, true), 50, 645, 720, 20, 12, hifi::muted);
        if (source.flow == EndpointFlow::capture && pairedPlayback.id.empty())
            label(g, u("系统声音需从对应虚拟播放端送入；录音端也可能是麦克风。"), 50, 683, 720, 22, 13);
        if (inputAudioSessions.available && inputAudioSessions.sessions.empty())
            label(g, u("未枚举到入口会话 · 核对播放器的输出设备"), 50, 683, 720, 22, 13);
        label(g, u(source.flow == EndpointFlow::capture ? pairedPlayback.id.empty()
            ? "这里不能由默认输出或播放会话推断接收端覆盖；请核对驱动配对与实际输入。"
            : currentPair ? "本次接入播放端的会话快照；可手动刷新，不证明接收端有信号。"
            : manualPair ? "用户选择的播放端会话快照；不证明驱动配对正确或接收端有信号。"
                : "只读上次配对播放端的会话快照；不证明接收端有信号，列表可能不完整。"
            : "入口与 DAC 分别查询；活动状态不等于音频正在经过 DSP，列表可能不完整。"), 50, 767, 720, 16, 10, hifi::muted);
        hifi::inset(g, {34, 797, 752, 173});
        label(g, "04 / DAC AUDIO SESSIONS", 50, 806, 720, 18, 10, hifi::accent);
        label(g, sessionSummary(audioSessions, sessionListsStale), 50, 828, 720, 20, 12, hifi::muted);
        if (audioSessions.available && audioSessions.sessions.empty())
            label(g, u("未枚举到会话 · 不能据此认定独占输出可用"), 50, 866, 720, 22, 13);
        label(g, u("程序音量 / 静音为共享会话只读快照；鼠标停在行上查看详情，不代表独占控制。"), 50, 950, 720, 16, 10, hifi::muted);
        hifi::inset(g, {34, 982, 752, 170});
        label(g, u("05 / WINDOWS DEVICE VOLUME · ") + (stale ? u("保留读数") : u("只读快照")), 50, 991, 720, 18, 10, hifi::accent);
        label(g, u("入口  · ") + volumeStatus(inputVolume), 50, 1017, 720, 20, 14,
            inputVolume.available && inputVolume.muted ? juce::Colour(0xffdfa175) : hifi::ink);
        label(g, volumeControlKind(inputVolume), 50, 1041, 720, 16, 10, hifi::muted);
        label(g, u("DAC  · ") + volumeStatus(outputVolume), 50, 1066, 720, 20, 14,
            outputVolume.available && outputVolume.muted ? juce::Colour(0xffdfa175) : hifi::ink);
        label(g, volumeControlKind(outputVolume), 50, 1090, 720, 16, 10, hifi::muted);
        label(g, u("百分比不是 PCM 增益；独占绕过软件控制，硬件控制仍可能生效。"), 50, 1118, 720, 16, 10, hifi::muted);
        label(g, u("这里不调整音量；播放器会话音量、YourRack 主音量与外部功放需分别核对。"), 50, 1136, 720, 14, 10, hifi::muted);
        const auto advice = routingAdvice();
        label(g, advice.title, 34, 1162, 752, 18, 12, hifi::accent);
        label(g, advice.action, 34, 1185, 752, 18, 11, hifi::ink);
        label(g, launchError ? u("未能打开 Windows 声音面板，请从系统设置手动打开。")
            : u("播放器可显式选择其他设备；默认指向或格式查询不能证明声音已经过 DSP。"), 34, 1206, 752, 20, 11, hifi::muted);
    }
    juce::String screenshot(const juce::File& file)
    {
        file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
        if (!stream || !stream->setPosition(0)) return "Cannot create setup screenshot.";
        stream->truncate(); juce::PNGImageFormat png;
        return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write setup screenshot.";
    }
private:
    friend class SystemControlView;
    void paintNative(juce::Graphics& g)
    {
        const auto& selected=*nativeSelection;
        label(g,"YourRack / NATIVE SYSTEM INSERT",34,25,750,18,10,hifi::accent);
        label(g,u("系统接入 · ASIO"),34,53,750,34,27);
        hifi::inset(g,{34,107,752,88});
        label(g,"01 / WINDOWS PLAYBACK BUS",50,116,720,18,10,hifi::accent);
        label(g,nativeBusText(),50,142,720,24,16);
        label(g,u("播放设备；与下方 ASIO 输入的对应关系由声卡回送接线决定。"),50,172,720,16,11,hifi::muted);
        hifi::inset(g,{34,206,752,88});
        label(g,"02 / ASIO INPUT",50,215,720,18,10,hifi::accent);
        label(g,nativeInputText(),50,241,720,24,16);
        label(g,u("通道编号从 1 开始；名称来自同一所选驱动的查询快照。"),50,271,720,16,11,hifi::muted);
        hifi::inset(g,{34,305,752,88});
        label(g,"03 / DSP > ASIO OUTPUT",50,314,720,18,10,hifi::accent);
        label(g,selected.driver.isEmpty() ? u("未选择 ASIO 驱动") : selected.driver,50,339,720,24,16);
        label(g,"OUT " + juce::String(selected.left+1) + " / " + juce::String(selected.right+1),50,369,720,16,12,hifi::muted);
        hifi::inset(g,{34,404,752,101});
        label(g,stale ? "CLOCK / RETAINED CONFIGURATION" : "CLOCK / REQUESTED CONFIGURATION",50,413,720,18,10,hifi::accent);
        label(g,(rate ? juce::String(rate)+" Hz" : "-- Hz") + u(" · ")
            + (period ? juce::String(period)+u(" 帧 buffer") : u("未选择 buffer")),50,440,720,24,17);
        label(g,u("同一驱动提供输入与输出；这里不显示 Windows 共享混音格式。"),50,474,720,16,11,hifi::muted);
        label(g,u("所选配置与通道名称不证明信号已经接通；实际格式、延迟与播放状态以启动结果为准。"),34,519,752,28,11,hifi::muted);
        if (launchError) label(g,u("未能打开 Windows 声音面板。"),34,550,752,18,11,hifi::accent);
    }
    std::wstring sessionInputId() const
    { return source.flow == EndpointFlow::capture ? pairedPlayback.id : source.id; }
    class SessionRows final : public juce::Component, public juce::TooltipClient
    {
    public:
        void update(const EndpointAudioSessions& snapshot)
        {
            sessions = snapshot.sessions;
            juce::StringArray description;
            for (const auto& item : sessions) description.add(SourceSetup::sessionName(item) + " / "
                + SourceSetup::sessionState(item) + " / " + SourceSetup::sessionVolumeDetail(item));
            setTitle(u("Windows 程序会话 · 只读快照")); setDescription(description.joinIntoString("\n"));
            setSize(700, juce::jmax(32, int(sessions.size()) * 30)); repaint();
        }
        juce::String getTooltip() override
        {
            const auto point = getMouseXYRelative();
            if (!getLocalBounds().contains(point)) return {};
            const int row = point.y / 30;
            return row >= 0 && size_t(row) < sessions.size() ? SourceSetup::sessionName(sessions[size_t(row)])
                + "\n" + SourceSetup::sessionVolumeDetail(sessions[size_t(row)]) : juce::String();
        }
        void paint(juce::Graphics& g) override
        {
            for (size_t i = 0; i < sessions.size(); ++i)
            {
                const auto& item = sessions[i]; const int y = int(i) * 30;
                if (i % 2 == 0) { g.setColour(hifi::ink.withAlpha(.025f)); g.fillRect(0, y, getWidth(), 29); }
                hifi::label(g, SourceSetup::sessionName(item), {8, y + 5, getWidth() - 280, 20}, 12, hifi::ink);
                hifi::label(g, SourceSetup::sessionState(item), {getWidth() - 270, y + 5, 76, 20}, 11,
                    item.state == 1 && !item.error ? hifi::accent : hifi::muted);
                hifi::screenLabel(g, SourceSetup::sessionVolumeText(item), {getWidth() - 190, y + 5, 182, 20}, 11,
                    item.muteAvailable && !item.muteError && item.muted ? juce::Colour(0xffdfa175) : hifi::ink);
            }
        }
    private:
        std::vector<EndpointAudioSession> sessions;
    };
    static juce::String u(const char* text) { return juce::String::fromUTF8(text); }
    static void label(juce::Graphics& g, const juce::String& text, int x, int y, int width, int height, float size,
                      juce::Colour colour = hifi::ink) { hifi::label(g, text, {x, y, width, height}, size, colour); }
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    juce::TextButton settings{u("Windows 声音面板")}, refresh{u("刷新设备信息")};
    juce::TextButton outputModeRecovery{u("调整输出模式…")};
    bool manualPair = false, currentPair = false;
    std::function<void()> refreshAction;
    EndpointAudioSessions audioSessions, inputAudioSessions;
    EndpointVolume inputVolume, outputVolume;
    SessionRows sessionRows, inputSessionRows;
    juce::Viewport sessionViewport, inputSessionViewport;
    RenderEndpoint source, output, pairedPlayback;
    InputOptions inputFormat;
    std::optional<ConnectionGuide::AsioSelection> nativeSelection;
    OutputOptions outputFormat;
    DefaultRenderEndpoints defaults;
    std::vector<RenderEndpoint> endpoints;
    juce::String mode;
    uint32_t rate = 0;
    uint32_t period = 0;
    uint32_t inputPeriodRequest = 0;
    bool exclusiveInputRequest = false;
    bool inputPcm24In32Request = false;
    bool stale = false, sessionListsStale = false, launchError = false, sessionRefreshRequested = false;
};
// The cabinet owns this ordinary child; the long inspection bodies keep their
// own read-only snapshots and scroll independently of the listening controls.
class SourceSetupPanel final : public juce::Component
{
public:
    SourceSetupPanel(std::function<void()> refresh, std::function<void()> back, std::function<void()> configure = {})
        : connectionGuide(refresh, std::move(back), std::move(configure)), setup(std::move(refresh))
    {
        setComponentID("input-interface-panel"); setWantsKeyboardFocus(true);
        setLookAndFeel(&theme);
        guideViewport.setViewedComponent(&connectionGuide, false); detailsViewport.setViewedComponent(&setup, false);
        guideViewport.setComponentID("connection-guide-scroll"); detailsViewport.setComponentID("connection-details-scroll");
        for (auto* viewport : {&guideViewport, &detailsViewport})
        {
            viewport->setScrollBarsShown(true, false); viewport->setWantsKeyboardFocus(true);
            viewport->setScrollOnDragMode(juce::Viewport::ScrollOnDragMode::never);
            addAndMakeVisible(viewport);
        }
        steps.setComponentID("connectionStepsTab"); details.setComponentID("connectionDetailsTab");
        steps.onClick = [this] { showDetails(false); }; details.onClick = [this] { showDetails(true); };
        scopeJump.setComponentID("connectionScopeJump");
        scopeJump.setTooltip(juce::String::fromUTF8("查看单播放器或 Windows 默认输出的接线说明选择；不会改变设备、声音或启动处理。"));
        scopeJump.onClick = [this]
        {
            showDetails(false); guideViewport.setViewPosition(0, 96);
            if (isShowing()) guideViewport.grabKeyboardFocus();
        };
        addAndMakeVisible(scopeJump); scopeJump.setWantsKeyboardFocus(true);
        addAndMakeVisible(pairing); pairing.setWantsKeyboardFocus(true);
        pairing.onClick = [this] { if (setup.onPairPlayback) setup.onPairPlayback(); };
        pairing.setTooltip(juce::String::fromUTF8("仅记住对应播放入口；不启动音频或改动默认设备。"));
        pairing.setVisible(false);
        for (auto* button : {&steps, &details})
        {
            addAndMakeVisible(button); button->setWantsKeyboardFocus(true);
            button->setColour(juce::TextButton::buttonOnColourId, juce::Colour(0xff66593f));
            button->setColour(juce::TextButton::textColourOnId, hifi::ink);
        }
        connectionGuide.onPlayerLayoutChanged = [this]
        {
            steps.setButtonText(juce::String::fromUTF8(connectionGuide.playerPathVisible() ? "播放去向" : "接入步骤"));
            scopeJump.setVisible(guideVisible() && !connectionGuide.entrySetupVisible() && !connectionGuide.playerPathVisible());
            guideViewport.setViewPosition(0, 0);
            repaint();
        };
        showDetails(false);
    }
    ~SourceSetupPanel() override
    {
        guideViewport.setViewedComponent(nullptr, false); detailsViewport.setViewedComponent(nullptr, false);
        setLookAndFeel(nullptr);
    }
    SourceSetup& view() noexcept { return setup; }
    ConnectionGuide& guide() noexcept { return connectionGuide; }
    bool guideVisible() const { return guideViewport.isVisible(); }
    void setEntrySetup(bool active, bool existingDriver = false)
    {
        if (!active && !connectionGuide.entrySetupVisible()) return;
        connectionGuide.showEntryHelp(active, active, existingDriver);
        showDetails(false);
        steps.setVisible(!active);
        details.setVisible(!active);
        if (active) pairing.setVisible(false);
        else connectionGuide.setSize(820, connectionGuide.playerPathVisible() ? 432 : 810);
        resized();
        guideViewport.setViewPosition(0, 0);
        repaint();
    }
    void showDetails(bool show)
    {
        if (show) connectionGuide.clearPathMeters();
        detailsViewport.setVisible(show); guideViewport.setVisible(!show);
        scopeJump.setVisible(!show && !connectionGuide.entrySetupVisible() && !connectionGuide.playerPathVisible());
        details.setToggleState(show, juce::dontSendNotification); steps.setToggleState(!show, juce::dontSendNotification);
    }
    void resized() override
    {
        if (connectionGuide.entrySetupVisible())
        {
            connectionGuide.setSize(getWidth(), getHeight());
            guideViewport.setBounds(getLocalBounds());
            return;
        }
        const int width = juce::jmin(getWidth(), 820 + guideViewport.getScrollBarThickness());
        const int x = (getWidth() - width) / 2;
        steps.setBounds(x + 20, 6, 156, 30); details.setBounds(x + 186, 6, 156, 30);
        scopeJump.setBounds(x + 360, 6, 192, 30);
        pairing.setBounds(x + 568, 6, 176, 30);
        for (auto* viewport : {&guideViewport, &detailsViewport})
            viewport->setBounds(x, 44, width, juce::jmax(1, getHeight() - 44));
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base);
        if (connectionGuide.entrySetupVisible() || (guideVisible() && connectionGuide.playerPathVisible())) return;
        const int width = juce::jmin(getWidth(), 820 + guideViewport.getScrollBarThickness());
        const int cue = guideVisible() ? 568 : 360;
        if (!pairing.isVisible()) hifi::label(g, juce::String::fromUTF8(guideVisible() ? "向下滚动查看恢复方法" : "上下滚动查看设备快照"),
            {(getWidth() - width) / 2 + cue, 6, juce::jmax(1, width - cue - 20), 30}, 11, hifi::muted);
    }
    hifi::LookAndFeel theme;
    ConnectionGuide connectionGuide;
    SourceSetup setup;
    juce::Viewport guideViewport, detailsViewport;
    juce::TextButton steps{juce::String::fromUTF8("接入步骤")}, details{juce::String::fromUTF8("设备详情")};
    juce::TextButton scopeJump{juce::String::fromUTF8("切换接入说明")};
    juce::TextButton pairing{juce::String::fromUTF8("配对播放端")};
};
// Retained for explicit callers outside the main cabinet.
class SourceSetupWindow final : public juce::DocumentWindow
{
public:
    explicit SourceSetupWindow(std::function<void()> refresh) : DocumentWindow(juce::String::fromUTF8("YourRack · 系统接入"), hifi::base, closeButton)
    {
        setUsingNativeTitleBar(true);
        setContentOwned(new SourceSetupPanel(std::move(refresh), [this] { setVisible(false); }), false); centreWithSize(820, 868);
    }
    SourceSetup& view() const
    { return static_cast<SourceSetupPanel*>(getContentComponent())->view(); }
    ConnectionGuide& guide() const { return static_cast<SourceSetupPanel*>(getContentComponent())->guide(); }
    bool guideVisible() const { return static_cast<SourceSetupPanel*>(getContentComponent())->guideVisible(); }
    void showDetails(bool show) { static_cast<SourceSetupPanel*>(getContentComponent())->showDetails(show); }
    void closeButtonPressed() override { setVisible(false); }
};
}
