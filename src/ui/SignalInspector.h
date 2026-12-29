#pragma once
#include "PanelTooltip.h"
#include "DigitalLoopbackPanel.h"
#include "HifiLookAndFeel.h"
#include "AudioRecovery.h"
#include <array>
#include <functional>
#include <initializer_list>
#include <vector>

namespace aura
{
// Control-thread publications only. No device queries, audio ownership, or
// aggregate latency estimate: these quantities describe different boundaries.
class SignalInspector final : public juce::Component
{
public:
    std::function<void()> onRecordTiming, onOpenTimingDirectory, onCheckOutputEffects;
    std::function<void(juce::Component&)> onInputPrefill;
    std::function<void()> onReviewOutput;
    void setOutputReviewAvailable(bool available) { setReadoutControl(reviewOutput, available); }
    std::function<void()> onPageSizeChanged;
    bool waitingForFirstRun() const noexcept { return firstRun; }
    enum class InputPrefillAction { adjust, cancelWait, cancellingWait, timedOut };
    void setInputPrefillControl(bool available, bool checking, bool live, InputPrefillAction action)
    {
        const char* caption = checking ? "正在检查缓冲…" : "调整缓冲…";
        const char* title = "调整入口缓冲";
        const char* detail = live ? "选择入口缓冲。立即切换会短暂断音。"
            : "核对所选入口缓冲后，按开关开始播放。";
        switch (action)
        {
            case InputPrefillAction::adjust: break;
            case InputPrefillAction::cancelWait:
                caption = title = "取消等待";
                detail = "播放继续，可取消等待静音。";
                break;
            case InputPrefillAction::cancellingWait:
                caption = title = "正在取消…";
                detail = "正在确认取消入口缓冲调整。";
                break;
            case InputPrefillAction::timedOut:
                caption = "立即切换…";
                title = "选择是否立即切换入口缓冲";
                detail = "当前缓冲保持原档。确认立即切换后，声音会短暂停顿。";
                break;
        }
        setReadoutControl(inputPrefill, available || checking || action != InputPrefillAction::adjust);
        inputPrefill.setEnabled((available || action != InputPrefillAction::adjust)
            && !checking && action != InputPrefillAction::cancellingWait);
        inputPrefill.setButtonText(juce::String::fromUTF8(caption));
        const auto accessibleTitle = juce::String::fromUTF8(title);
        if (inputPrefill.getTitle() != accessibleTitle) inputPrefill.setTitle(accessibleTitle);
        const auto help = juce::String::fromUTF8(detail);
        if (inputPrefill.getTooltip() != help) inputPrefill.setTooltip(help);
    }
    void setOutputEffectsState(bool available, bool canCheck, bool pending, bool liveReadout, bool comparing)
    {
        setReadoutControl(outputEffects, available);
        outputEffects.setEnabled(canCheck && !pending);
        outputEffects.setButtonText(juce::String::fromUTF8(pending ? "正在读取音效…" : comparing ? "对比音效"
            : liveReadout ? "查看本次音效" : "检查 Windows 音效"));
        outputEffects.setTitle(juce::String::fromUTF8(comparing ? "对比切换前后的 Windows 音效"
            : liveReadout ? "查看本次实际共享输出的 Windows 音效" : "比较普通共享和 RAW 的 Windows 音效"));
        outputEffects.setTooltip(juce::String::fromUTF8(comparing
            ? "查看切换前后实际输出流各自报告的音效。"
            : liveReadout
            ? "查看本次输出启动时报告的 Windows 音效。"
            : "停止后比较当前 Windows 输出设备的普通共享与 RAW 音效列表。"));
    }
    void setLoopbackNavigation(std::function<void()> action)
    {
        jumpLoopback.onClick = std::move(action);
        setReadoutControl(jumpLoopback, bool(jumpLoopback.onClick));
    }
    void setDiagnosticState(bool pending, bool canArm, bool canOpen)
    {
        const bool changed = recordTiming.getToggleState() != pending;
        recordTiming.setButtonText(juce::String::fromUTF8(pending ? "取消缓冲短测" : "下次播放测缓冲"));
        recordTiming.setToggleState(pending, juce::dontSendNotification);
        recordTiming.setEnabled(canArm);
        const auto name = juce::String::fromUTF8(pending ? "取消下次播放的缓冲短测" : "下次播放测缓冲，只记录时序，不保存声音");
        if (recordTiming.getTitle() != name) recordTiming.setTitle(name);
        openTiming.setEnabled(canOpen);
        recordTiming.setVisible(canArm || pending || firstRun);
        if (openTiming.isVisible() != canOpen)
        {
            openTiming.setVisible(canOpen);
            if (!firstRun) positionTimingKeys();
        }
        if (firstRun && changed) repaint(firstRunFace().timing);
    }
    static juce::String clockTrackingStatus(const juce::var& state)
    {
        const auto path = state["clockRatePath"];
        if ((path.isInt() || path.isInt64()) && int(path) == 6)
            return juce::String::fromUTF8("最近处理块：暂用最近设备速率，缓冲保护保持");
        if ((path.isInt() || path.isInt64()) && int(path) == 5)
            return juce::String::fromUTF8("最近处理块：设备时钟学习中，缓冲保护保持");
        if ((path.isInt() || path.isInt64()) && int(path) == 4)
            return juce::String::fromUTF8("最近处理块：设备时钟速率与缓冲调节");
        if ((path.isInt() || path.isInt64()) && int(path) == 3)
            return juce::String::fromUTF8("最近处理块：音频速率与缓冲调节");
        const auto request = state["experimentalClockRate"];
        if (!request.isBool() || !bool(request)) return juce::String::fromUTF8("设备时钟跟踪：未请求");
        if (!(path.isInt() || path.isInt64())) return juce::String::fromUTF8("时钟跟踪已请求 · 实际路径未确认");
        if (int(path) == 1) return juce::String::fromUTF8("时钟跟踪已请求 · 最近处理块采用设备时钟");
        if (int(path) == 0) return juce::String::fromUTF8("时钟跟踪已请求 · 尚无已确认处理块");
        if (int(path) != 2) return juce::String::fromUTF8("时钟跟踪已请求 · 实际路径未确认");
        const int reason = int(state["clockRateFallbackReason"]);
        return juce::String::fromUTF8("时钟跟踪已请求 · 最近处理块回退缓冲控制：")
            + juce::String::fromUTF8(reason == 1 ? "时钟 / 参考未就绪" : reason == 2 ? "源缓冲余量不足"
                : reason == 3 ? "漂移校正已关闭" : "原因未确认");
    }
    SignalInspector()
    {
        recordTiming.setComponentID("recordNextTransportTiming");
        openTiming.setComponentID("openTransportTiming"); openTiming.setButtonText(juce::String::fromUTF8("打开记录文件夹"));
        recordTiming.setTooltip(juce::String::fromUTF8("手动启动并播放一段声音，停止后回到这里查看 WASAPI 缓冲短测。可改一项缓冲再测一次，比较两次结果。只记录时序，不记录音频样本。再次点击取消。"));
        openTiming.setTooltip(juce::String::fromUTF8("打开本窗口最近一次运行的记录文件夹；停止并完成清理后可用。时序文件为 render-deadline-timing.json，不包含音频样本，也不会自动上传。"));
        recordTiming.onClick = [this] { if (recordTiming.isEnabled() && onRecordTiming) onRecordTiming(); };
        openTiming.onClick = [this] { if (openTiming.isEnabled() && onOpenTimingDirectory) onOpenTimingDirectory(); };
        addAndMakeVisible(recordTiming); addAndMakeVisible(openTiming); setDiagnosticState(false, false, false);
        jumpLoopback.setComponentID("showDigitalLoopback");
        jumpLoopback.setButtonText(juce::String::fromUTF8("数字回采  ↓"));
        jumpLoopback.setTooltip(juce::String::fromUTF8("测量 ASIO 声卡的数字回环，可包含已保存的机架。不含 Windows 入口、DAC 和声学路径。"));
        addChildComponent(jumpLoopback);
        outputEffects.setComponentID("checkWindowsOutputEffects");
        outputEffects.onClick = [this] { if (outputEffects.isEnabled() && onCheckOutputEffects) onCheckOutputEffects(); };
        addChildComponent(outputEffects);
        inputPrefill.setComponentID("measurementInputPrefill");
        inputPrefill.setTitle(juce::String::fromUTF8("调整入口预填充"));
        inputPrefill.onClick = [this] { if (inputPrefill.isEnabled() && inputPrefill.isVisible() && onInputPrefill) onInputPrefill(inputPrefill); };
        addChildComponent(inputPrefill);
        reviewOutput.setComponentID("measurementReviewOutput");
        reviewOutput.setButtonText(juce::String::fromUTF8("输出设置…"));
        reviewOutput.setTooltip(juce::String::fromUTF8("打开接线页的输出模式、采样率、位深和周期。"));
        reviewOutput.onClick = [this] { if (reviewOutput.isVisible() && onReviewOutput) onReviewOutput(); };
        addChildComponent(reviewOutput);
        recovery.setMultiLine(true); recovery.setReadOnly(true); recovery.setScrollbarsShown(true);
        recovery.setColour(juce::TextEditor::backgroundColourId, hifi::base);
        recovery.setColour(juce::TextEditor::textColourId, hifi::ink);
        recovery.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
        recovery.setFont(juce::Font(juce::FontOptions(14)));
        recovery.setComponentID("audioRecovery"); recovery.setTitle(juce::String::fromUTF8("故障原因与恢复指引"));
        addChildComponent(recovery);
        samplePath.setComponentID("sampleRatePath"); samplePath.setTitle(juce::String::fromUTF8("入口、DSP 与输出流采样率"));
        samplePath.getProperties().set("auraPixelDisplay", true);
        samplePath.setFont(juce::Font(juce::FontOptions(14)));
        samplePath.setColour(juce::Label::textColourId, hifi::accent);
        addAndMakeVisible(samplePath);
        startupQueue.setComponentID("startupInputQueue");
        startupQueue.setTitle(juce::String::fromUTF8("起播时的实际排队"));
        startupQueue.getProperties().set("auraPixelDisplay", true);
        startupQueue.setFont(juce::Font(juce::FontOptions(11)));
        startupQueue.setColour(juce::Label::textColourId, hifi::muted);
        addChildComponent(startupQueue);
        ducking.setComponentID("outputDucking"); ducking.setTitle(juce::String::fromUTF8("YourRack 输出会话通信衰减偏好"));
        ducking.getProperties().set("auraPixelDisplay", true);
        ducking.setFont(juce::Font(juce::FontOptions(12)));
        ducking.setColour(juce::Label::textColourId, hifi::muted);
        addAndMakeVisible(ducking);
    }
    void resized() override
    {
        if (firstRun)
        {
            const auto face = firstRunFace();
            const auto key = [&](juce::Rectangle<int> box)
            { return juce::Rectangle<int>(box.getRight() - 202, box.getCentreY() - 22, 184, 44); };
            recordTiming.setBounds(key(face.timing));
            jumpLoopback.setBounds(key(face.loop));
            openTiming.setBounds(getWidth() - 216, 25, 184, 36);
            const auto y = getHeight() - 59;
            inputPrefill.setBounds(32, y, 160, 34);
            reviewOutput.setBounds(204, y, 160, 34);
            outputEffects.setBounds(getWidth() - 224, y, 192, 34);
            return;
        }
        positionTimingKeys();
        jumpLoopback.setBounds(getWidth() - 178, 82, 146, 28);
        outputEffects.setBounds(getWidth() - 350, 82, 162, 28);
        const auto input = readoutBounds(0);
        inputPrefill.setBounds(input.getRight() - 128, input.getY() + 5, 112, 27);
        samplePath.setBounds(32, 358, getWidth() - 64, 22);
        reviewOutput.setBounds(getWidth() - 152, 380, 120, 24);
        startupQueue.setBounds(32, 404, getWidth() - 64, 19);
        const auto health = healthBounds();
        ducking.setBounds(32, health.getBottom() + 42, getWidth() - 64, 22);
        recovery.setBounds(health.reduced(18, 10).withTrimmedTop(31));
        refreshReadings();
    }
    juce::String screenshot(const juce::File& file)
    {
        file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()) return "Cannot create signal screenshot.";
        juce::PNGImageFormat png;
        return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write signal screenshot.";
    }
    struct Reading
    {
        juce::String value, detail;
        bool outputGainMayHelp = false;
    };
    static bool asioOutput(const juce::var& status)
    { return status["outputBackend"].isString() && status["outputBackend"].toString() == "asio"; }
    static juce::String outputStreamLabel(const juce::var& status)
    {
        if (asioOutput(status)) return juce::String::fromUTF8("ASIO 流配置");
        return juce::String::fromUTF8(status["outputMode"].toString() == "exclusive" ? "独占流配置"
            : status["outputMode"].toString() == "shared-raw" ? "共享 RAW 流配置" : "共享流配置");
    }
    static juce::String wasapiOutputStreamLatency(const juce::var& status)
    {
        const auto latency = status["wasapiOutputStreamLatency100ns"];
        if (status["outputBackend"] != juce::var("wasapi") || status["renderEverStarted"] != juce::var(true)
            || !(latency.isInt() || latency.isInt64()) || juce::int64(latency) < 0) return {};
        if (juce::int64(latency) == 0) return juce::String::fromUTF8("Windows 流延迟 · 报告为 0");
        return juce::String::fromUTF8("Windows 报告流延迟上限 ") + juce::String(double(juce::int64(latency)) / 10000.0, 2) + " ms";
    }
    static Reading asioDriverStatus(const juce::var& status)
    {
        auto channel = [&](const char* key)
        {
            const auto value = status[key];
            return (value.isInt() || value.isInt64()) && juce::int64(value) >= 0 && juce::int64(value) < INT32_MAX
                ? juce::String(juce::int64(value) + 1) : juce::String::fromUTF8("—");
        };
        double frames = 0, rate = 0;
        const bool known = status["asioOutputLatencyKnown"].isBool() && bool(status["asioOutputLatencyKnown"])
            && number(status, "asioOutputLatencyFrames", frames) && frames <= INT32_MAX && std::floor(frames) == frames
            && number(status, "outputClientRate", rate) && rate > 0 && rate <= 768000 && std::floor(rate) == rate;
        const auto latency = known ? juce::String(frames * 1000 / rate, 2) + " ms / " + juce::String(frames, 0)
            + juce::String::fromUTF8(" 帧") : juce::String::fromUTF8("未报告");
        return {juce::String::fromUTF8("ASIO 通道 ") + channel("asioLeftChannel") + " / " + channel("asioRightChannel")
                + juce::String::fromUTF8(" · 驱动报告输出延迟 ") + latency + juce::String::fromUTF8(" · 非整机实测"),
            juce::String::fromUTF8("通道按硬件索引加一显示；不是 Windows 播放端映射。输出延迟来自驱动，可能已包含缓冲周期，不能与上方数值相加。ASIO 输出不使用 Windows 输出会话衰减偏好，上游应用仍可能被 Windows 衰减。停止后保留上次读数。")} ;
    }
    static Reading outputDuckingStatus(const juce::var& status)
    {
        const auto scope = juce::String::fromUTF8("仅限 YourRack 的输出会话；上游应用仍可能被 Windows 衰减。API 确认不等于实际通信电平测量。");
        const auto phase = status["outputDuckingState"], error = status["outputDuckingError"];
        const bool typedError = error.isInt() || error.isInt64();
        if (!(phase.isInt() || phase.isInt64()) || !typedError)
            return {juce::String::fromUTF8("通信自动衰减偏好 · 未确认"), scope};
        const auto code = static_cast<juce::int64>(phase);
        if (code == 1 && static_cast<juce::int64>(error) == 0)
            return {juce::String::fromUTF8("通信自动衰减 · 独占输出不适用"), scope};
        if (code == 2 && static_cast<juce::int64>(error) == 0)
            return {juce::String::fromUTF8("退出通信自动衰减 · YourRack 输出会话设置已确认"), scope};
        if (code >= 3 && code <= 5 && static_cast<juce::int64>(error) < 0
            && static_cast<juce::int64>(error) >= -2147483648LL)
        {
            const auto stage = juce::String::fromUTF8(code == 3 ? "获取会话" : code == 4 ? "会话接口" : "设置偏好");
            return {juce::String::fromUTF8("通信自动衰减偏好 · ") + stage + juce::String::fromUTF8("失败 · 0x")
                + juce::String::toHexString(uint32_t(static_cast<juce::int64>(error))).paddedLeft('0', 8), scope};
        }
        return {juce::String::fromUTF8(code == 0 ? "通信自动衰减偏好 · 尚未设置" : "通信自动衰减偏好 · 未确认"), scope};
    }
    static juce::int64 positiveCount(const juce::var& state, const char* key)
    {
        const auto value = state[key];
        if (!value.isInt() && !value.isInt64()) return 0;
        return juce::jmax(juce::int64(0), static_cast<juce::int64>(value));
    }
    static Reading integrity(const juce::var& state, bool running, bool includeRecoveredShortage = true)
    {
        if (!running) return {};
        const auto clips = positiveCount(state, "outputClippedSamples");
        const auto misses = positiveCount(state, "deadlineMisses"), dropped = positiveCount(state, "lateDropped");
        const auto recentOrLegacy = [&](const char* key)
        {
            const auto reading = state[key];
            return !reading.isBool() || bool(reading);
        };
        if (clips && recentOrLegacy("renderRecentClipping"))
            return {juce::String::fromUTF8("整数输出转换已发生削波"),
                juce::String::fromUTF8(state["renderRecentClipping"].isBool()
                    ? "最近约两秒检测到削波。本次累计 " : "本次累计 ") + juce::String(clips)
                + juce::String::fromUTF8(" 个样本。可降低主输出增益，观察计数是否继续增加。"), true};
        if (misses || dropped)
            return {juce::String::fromUTF8("处理管线未及时交付音频"), juce::String::fromUTF8("本次累计错过 deadline / 迟到丢弃：")
                + (state.hasProperty("deadlineMisses") ? counter(state, "deadlineMisses") : juce::String::fromUTF8("—")) + " / "
                + (state.hasProperty("lateDropped") ? counter(state, "lateDropped") : juce::String::fromUTF8("—"))
                + juce::String::fromUTF8("；停止后可增加处理余量、调整 buffer 或减轻插件负载。这些不是此刻故障率。")};
        const auto recoveryActive = state["clockRecoveryActive"];
        if (includeRecoveredShortage || !recoveryActive.isBool() || bool(recoveryActive))
        {
            const auto compensation = shortageCompensation(state);
            if (compensation.value.isNotEmpty()) return compensation;
        }
        const auto capture = captureIntegrity(state);
        if (capture.value.isNotEmpty()) return capture;
        const auto pressure = inputBufferPressure(state);
        if (pressure.value.isNotEmpty()) return pressure;
        double estimated = 0;
        if (recentOrLegacy("renderRecentEstimatedOverload") && validRenderPeak(state)
            && number(state, "renderEstimatedPeak", estimated) && estimated > 1)
            return {juce::String::fromUTF8("送出前估计峰值超满刻度"),
                juce::String::fromUTF8(state["renderRecentEstimatedOverload"].isBool()
                    ? "最近约两秒检测到过载。本次保持值 " : "本次保持值 ")
                + juce::String(20 * std::log10(estimated), 2)
                + juce::String::fromUTF8(" dBTP（估计） · 8×64 FIR。可降低主输出增益留出余量。估计发生在量化、抖动和 DAC 之前。"), true};
        return {};
    }
    static juce::String inputBufferOccupancy(const juce::var& state)
    {
        double frames = 0;
        if (!number(state, "clockBufferedInputFrames", frames)) return juce::String::fromUTF8("— 帧");
        auto label = juce::String(frames, 1);
        const auto capacity = state["clockInputCapacityFrames"];
        if (capacity.isInt() && int(capacity) > 0 && int(capacity) >= frames)
            label += " / " + capacity.toString();
        label += juce::String::fromUTF8(" 帧");
        if (bool(state["fixedSrcActive"])) label += " @ " + counter(state, "clockInputRate") + " Hz";
        return label;
    }
    static Reading currentInputQueue(const juce::var& state, bool running)
    {
        if (!running || state["phase"] != juce::var("running") || state["captureEverStarted"] != juce::var(true)) return {};
        const bool converted = state["clockFrameUnit"] == juce::var("converted-input");
        if (!converted && state["clockFrameUnit"] != juce::var("raw-input")) return {};
        if (converted != (state["fixedSrcActive"] == juce::var(true))) return {};
        double frames = 0, capacity = 0, hz = 0, endpointHz = 0;
        if (!number(state, "clockBufferedInputFrames", frames) || !number(state, "clockInputCapacityFrames", capacity)
            || capacity <= 0 || frames > capacity || !number(state, "clockInputRate", hz)
            || hz <= 0 || hz > 768000 || std::floor(hz) != hz
            || !number(state, converted ? "outputClientRate" : "inputRate", endpointHz) || endpointHz != hz) return {};
        auto detail = juce::String(frames, 0) + juce::String::fromUTF8(" 帧 / ") + juce::String(hz / 1000, 1) + " kHz";
        double target = 0;
        // These counters share the queue's own clock. The raw startup
        // prefill request includes support needed to prepare the converter.
        if (number(state, "clockInputTargetFrames", target) && target > 0 && target < capacity && std::floor(target) == target)
            detail += juce::String::fromUTF8(" · 运行目标 ") + juce::String(target * 1000.0 / hz, 2) + " ms";
        return {juce::String(frames * 1000.0 / hz, 2) + " ms", detail};
    }
    static Reading startupInputQueue(const juce::var& state)
    {
        if (state["captureEverStarted"] != juce::var(true) || state["renderEverStarted"] != juce::var(true)
            || state["clockFrameUnit"] != juce::var("raw-input") || state["fixedSrcActive"] != juce::var(false)
            || bool(state["experimentalClockRate"])) return {};
        double queued = 0, capacity = 0, rate = 0, inputRate = 0;
        if (!positiveCount(state, "clockStartupObservedOutputFrames")
            || !number(state, "clockStartupInitialInputFrames", queued) || queued <= 0
            || !number(state, "clockInputCapacityFrames", capacity) || queued > capacity
            || !number(state, "clockInputRate", rate) || !number(state, "inputRate", inputRate) || inputRate != rate
            || rate < 8000 || rate > 384000 || std::floor(rate) != rate) return {};
        auto label = juce::String::fromUTF8("起播排队 ") + juce::String(queued * 1000.0 / rate, 2) + " ms";
        double trimmed = 0;
        if (number(state, "clockStartupTrimmedInputFrames", trimmed) && trimmed > 0
            && std::floor(trimmed) == trimmed && trimmed <= capacity - queued)
            label += juce::String::fromUTF8(" · 收回静音 ") + juce::String(trimmed * 1000.0 / rate, 2) + " ms";
        return {label, juce::String::fromUTF8("首次从入口缓冲读取时剩余的音频时长，已扣除收回的静音。ASIO 数字回环不经过 Windows 入口。")};
    }
    static Reading inputBufferPressure(const juce::var& state)
    {
        if (state["phase"] != juce::var("running") || !AudioRecovery::exclusiveQueueRate(state)) return {};
        double stored = 0, capacity = 0, target = 0;
        if (!number(state, "clockBufferedInputFrames", stored) || !number(state, "clockInputCapacityFrames", capacity)
            || !number(state, "clockInputTargetFrames", target) || target <= 0 || target >= capacity
            || stored > capacity || stored < .75 * capacity || stored < 1.5 * target)
            return {};
        const bool matchRate = state["clockFrameUnit"] == juce::var("raw-input") && state["inputRate"] != state["outputClientRate"];
        return {juce::String::fromUTF8("入口缓冲接近满载"),
            juce::String::fromUTF8("本次输入缓冲已占用 ") + juce::String(juce::roundToInt(100.0 * stored / capacity))
                + juce::String::fromUTF8(matchRate ? "%。若持续出现，停机后可试用更大的输出周期，或核对输入与输出采样率。"
                    : "%。若持续出现，停机后可试用更大的输出周期。")};
    }
    static Reading captureIntegrity(const juce::var& state)
    {
        const auto markers = positiveCount(state, "captureRecoveries");
        const auto missing = positiveCount(state, "captureConcealedFrames");
        const auto reported = state["captureConcealedFrames"];
        const bool framesKnown = (reported.isInt() || reported.isInt64()) && static_cast<juce::int64>(reported) >= 0;
        if (!markers && !missing) return {};
        auto detail = juce::String::fromUTF8("本次累计中断标记 ") + juce::String(markers)
            + juce::String::fromUTF8(" 个音频包；这不是独立中断次数。已补齐 ")
            + counter(state, "captureConcealedFrames") + juce::String::fromUTF8(" 个输入帧");
        const auto hz = positiveCount(state, "inputRate");
        if (missing && hz)
            detail += " (" + juce::String(1000.0 * double(missing) / double(hz), 2) + " ms)";
        const auto waveform = std::min(missing, positiveCount(state, "captureWaveformConcealedFrames"));
        if (waveform)
            detail += juce::String::fromUTF8("；其中 ") + juce::String(waveform)
                + juce::String::fromUTF8(" 帧用缺口两侧一致的周期波形补齐，缺失原声无法验证。")
                + (waveform < missing ? juce::String::fromUTF8("其他缺帧采用短淡化。") : juce::String());
        else detail += juce::String::fromUTF8(missing
            ? "；缺失声音无法还原，边界已作短淡化。"
            : framesKnown ? "；未记录到位置缺帧。输入音频仍可能已有静音，帧位置无法判断内容是否完整。"
            : "；缺帧读数未报告，不能判断是否存在声音损失。");
        detail += juce::String::fromUTF8(" 若计数继续增长，请检查播放应用与虚拟设备。以上是累计记录，不代表此刻中断或扬声器已出声。");
        return {juce::String::fromUTF8(missing ? "入口缺帧 · 播放继续" : "入口标记异常 · 播放继续"), detail};
    }
    static Reading shortageCompensation(const juce::var& state)
    {
        const auto used = AudioRecovery::programmeInsertedFrames(state);
        if (!used) return {};
        const auto episodes = positiveCount(state, "clockRecoveryEpisodes");
        const auto hz = positiveCount(state, "outputRate");
        const auto active = state["clockRecoveryActive"];
        const bool recovering = active.isBool() && bool(active);
        auto detail = juce::String::fromUTF8("本次路线恢复 ") + juce::String(episodes)
            + juce::String::fromUTF8(" 次；常规补偿 ") + juce::String(used)
            + juce::String::fromUTF8(" 帧（") + (hz ? juce::String(1000.0 * double(used) / double(hz), 2) : juce::String::fromUTF8("—"))
            + juce::String::fromUTF8(" ms），累计上限 ") + counter(state, "clockRecoveryBudgetOutputFrames")
            + juce::String::fromUTF8(" 帧。有效输入按原顺序继续，DSP 尾音保持。常规恢复淡入会改变增益。预算耗尽会停止处理。");
        if (const auto idle = idlePause(state); idle.value.isNotEmpty()) detail += " " + idle.detail;
        const auto capture = captureIntegrity(state);
        if (capture.value.isNotEmpty()) detail += " " + capture.detail;
        return {juce::String::fromUTF8(recovering ? "入口欠供给 · 正在恢复" : "入口欠供给 · 已继续播放"), detail};
    }
    static Reading idlePause(const juce::var& state)
    {
        const auto inserted = positiveCount(state, "clockIdleInsertedOutputFrames");
        if (!inserted || inserted > positiveCount(state, "clockInsertedOutputFrames")) return {};
        const auto trimmed = positiveCount(state, "clockIdleTrimmedInputFrames");
        const auto detail = juce::String::fromUTF8("曲间静音累计追加 ") + juce::String(inserted)
            + juce::String::fromUTF8(" 个输出帧，收回 ") + juce::String(trimmed)
            + juce::String::fromUTF8(" 个输入帧。当前排队可在「测量」查看。");
        return {juce::String::fromUTF8("曲间静音 · 追加 ") + juce::String(inserted)
            + juce::String::fromUTF8(" 输出帧 / 收回 ") + juce::String(trimmed)
            + juce::String::fromUTF8(" 输入帧"), detail};
    }
    static bool number(const juce::var& status, const char* key, double& result)
    {
        const auto value = status[key];
        if (!value.isInt() && !value.isInt64() && !value.isDouble()) return false;
        result = double(value); return std::isfinite(result) && result >= 0;
    }
    static bool validRenderPeak(const juce::var& status)
    {
        return status["renderPeakObserved"].isBool() && bool(status["renderPeakObserved"])
            && status["renderPeakValid"].isBool() && bool(status["renderPeakValid"]);
    }
    struct RenderPeaks
    {
        juce::String sample, reconstructed;
        bool sampleOverload = false, reconstructedOverload = false;
    };
    static RenderPeaks renderPeak(const juce::var& status)
    {
        double sample = 0, estimated = 0;
        if (!validRenderPeak(status) || !number(status, "renderSamplePeak", sample)
            || !number(status, "renderEstimatedPeak", estimated))
            return {juce::String::fromUTF8("未报告"), juce::String::fromUTF8("未报告")};
        auto db = [](double value) { return value > 0 ? juce::String(20 * std::log10(value), 2) : juce::String::fromUTF8("−∞"); };
        return {db(sample) + " dBFS", db(estimated) + " dBTP", sample > 1, estimated > 1};
    }
    static Reading duration(const juce::var& status, const char* framesKey, const char* rateKey, bool allowZero = true)
    {
        double frames = 0, hz = 0;
        if (!number(status, framesKey, frames) || !number(status, rateKey, hz) || hz <= 0 || (!allowZero && frames == 0))
            return {juce::String::fromUTF8("— ms"), juce::String::fromUTF8("尚无有效状态")};
        return {juce::String(frames * 1000.0 / hz, 2) + " ms",
            juce::String(frames, 0) + juce::String::fromUTF8(" 帧 / ") + juce::String(hz / 1000, 1) + " kHz"};
    }
    static juce::String counter(const juce::var& status, const char* key)
    {
        double value = 0;
        return number(status, key, value) ? status[key].toString() : juce::String::fromUTF8("—");
    }
    static Reading ratePath(const juce::var& status)
    {
        auto rate = [&](const char* key)
        {
            double hz = 0;
            return number(status, key, hz) && hz > 0 && hz <= 768000 && std::floor(hz) == hz ? hz : 0.0;
        };
        const auto input = rate("inputRate"), base = rate("workerPreparedRate"), output = rate("outputClientRate");
        const auto reported = rate("workerInternalRate");
        const auto factorValue = status["workerOversampling"];
        const int factor = factorValue.isInt() ? int(factorValue) : 0;
        const bool validInternal = base && (factor == 1 || factor == 2 || factor == 4 || factor == 8)
            && reported == base * factor && reported <= 384000;
        auto label = [](double hz) { return hz > 0 ? juce::String(hz / 1000.0, 1) + " kHz" : juce::String::fromUTF8("—"); };
        const auto path = juce::String::fromUTF8("入口 ") + label(input) + juce::String::fromUTF8(" → 传输 ") + label(base)
            + juce::String::fromUTF8(" → 内部 ") + (validInternal ? label(reported) + " (" + juce::String(factor) + juce::String::fromUTF8("×)") : juce::String::fromUTF8("未报告"))
            + juce::String::fromUTF8(" → 输出流 ") + label(output);
        auto kind = juce::String::fromUTF8("等待实际流配置");
        if (input && base && output)
            kind = base != output ? juce::String::fromUTF8("传输 / 输出流采样率待核对")
                : input != base ? juce::String::fromUTF8("入口重采样") : juce::String::fromUTF8("同标称采样率");
        return {path + " · " + kind, juce::String::fromUTF8("入口是实际捕获的流采样率，音乐文件原始采样率请在播放器查看。传输是处理进程准备的基础时钟，内部率取自同一处理图的实际报告。输出流是应用与驱动协商的采样率；共享模式下，Windows 可能继续转换。同标称采样率仍可能有异步时钟补偿，不等于 bit-perfect。停止后保留上次配置。")};
    }
    void update(const juce::var& next, const juce::String& phase, bool running, bool owned)
    {
        // Blank hardware must not suggest four failed measurements. A
        // retained or faulted publication still owns the normal readouts.
        const bool waiting = !running && !owned && !next.isObject() && jumpLoopback.isVisible();
        const bool unchanged = firstRun && waiting && phase == phaseLabel;
        state = next; phaseLabel = phase; active = running;
        if (firstRun != waiting)
        {
            firstRun = waiting;
            samplePath.setVisible(!waiting);
            ducking.setVisible(!waiting);
            recordTiming.setVisible(waiting || recordTiming.isEnabled() || recordTiming.getToggleState());
            openTiming.setVisible(openTiming.isEnabled());
            if (onPageSizeChanged) onPageSizeChanged();
            resized();
        }
        if (firstRun)
        {
            startupQueue.setVisible(false);
            recovery.setVisible(false);
            if (!unchanged) repaint();
            return;
        }
        const auto duck = asioOutput(state) ? asioDriverStatus(state) : outputDuckingStatus(state);
        ducking.setTitle(juce::String::fromUTF8(asioOutput(state) ? "ASIO 硬件通道与驱动报告输出延迟" : "YourRack 输出会话通信衰减偏好"));
        ducking.setText(duck.value, juce::dontSendNotification); ducking.setTooltip(duck.detail); ducking.setDescription(duck.detail);
        const auto path = ratePath(state);
        const auto encoding = outputEncodingLine();
        const auto pathDetail = encoding.isEmpty() ? path.detail : encoding + "\n"
            + juce::String::fromUTF8("DAC 的实际输出精度需单独测量。") + path.detail;
        samplePath.setText(path.value, juce::dontSendNotification); samplePath.setTooltip(pathDetail);
        samplePath.setDescription(pathDetail);
        const auto startup = startupInputQueue(state);
        startupQueue.setVisible(startup.value.isNotEmpty());
        startupQueue.setText(startup.value, juce::dontSendNotification);
        startupQueue.setDescription(startup.detail); startupQueue.setTooltip(startup.detail);
        const auto help = AudioRecovery::describe(state);
        recovery.setVisible(help.title.isNotEmpty());
        if (help.title.isNotEmpty())
        {
            auto details = help.action + "\n\n" + juce::String::fromUTF8("原始原因：") + state["reason"].toString()
                + " · HRESULT 0x" + juce::String::toHexString(static_cast<uint32_t>(static_cast<juce::int64>(state["error"]))).paddedLeft('0', 8);
            const auto worker = state["workerInitializationError"];
            if (worker.isString() && worker.toString().isNotEmpty()) details += "\nDSP: " + worker.toString().substring(0, 256);
            // Keep a user's selection/scroll position when the same publication repeats.
            if (recovery.getText() != details) recovery.setText(details, false);
        }
        publication = owned ? juce::String::fromUTF8("本次播放 · 最近读数")
            : next.isObject() ? juce::String::fromUTF8("上次播放 · 读数已保留")
            : juce::String::fromUTF8("开机后显示读数");
        refreshReadings();
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base);
        if (firstRun) { paintFirstRun(g); return; }
        hifi::rackFace(g, getLocalBounds().reduced(8), hifi::RackRole::lane);
        const auto glass = [&](juce::Rectangle<int> box)
        {
            if (g.clipRegionIntersects(box)) hifi::lacquerGlass(g, box.toFloat(), 4.f);
        };
        for (int i = 0; i < 4; ++i) glass(readoutBounds(i));
        glass(healthBounds());
        for (const auto& line : readings)
            if (g.clipRegionIntersects(line.bounds.expanded(2)))
                hifi::screenText(g, line.value, line.bounds, line.size, line.colour);
    }
private:
    juce::Rectangle<int> readoutBounds(int index) const
    {
        const int width = (getWidth() - 80) / 2;
        return {32 + (index % 2) * (width + 16), 114 + (index / 2) * 126, width, 114};
    }
    juce::Rectangle<int> healthBounds() const
    {
        return {32, 446, getWidth() - 64, juce::jlimit(190, 227, getHeight() - 524)};
    }
    void positionTimingKeys()
    {
        recordTiming.setBounds(getWidth() - (openTiming.isVisible() ? 420 : 216), 22, 184, 34);
        openTiming.setBounds(getWidth() - 226, 22, 194, 34);
    }
    struct DisplayLine
    {
        juce::String value;
        juce::Rectangle<int> bounds;
        float size;
        juce::Colour colour;
        bool operator==(const DisplayLine&) const = default;
    };
    std::vector<DisplayLine> readings;
    void setReadoutControl(juce::Button& control, bool visible)
    {
        if (control.isVisible() == visible) return;
        control.setVisible(visible);
        refreshReadings();
    }
    // A fresh publication often only changes the queue or the clock. Compare
    // actual printed text (including units, tint and placement) so sub-digit
    // jitter never forces the rest of the instrument to be painted again.
    void refreshReadings()
    {
        if (firstRun || getWidth() <= 0) return;
        size_t index = 0;
        const bool showing = isShowing();
        const auto text = [&](const juce::String& value, int x, int y, int w, int h, float size, juce::Colour colour)
        {
            DisplayLine next{value, {x, y, w, h}, size, colour};
            if (index == readings.size()) readings.push_back(std::move(next));
            else
            {
                auto& previous = readings[index];
                if (previous == next) { ++index; return; }
                if (showing && previous.bounds != next.bounds) repaint(previous.bounds.expanded(2));
                previous = std::move(next);
            }
            if (showing) repaint(readings[index].bounds.expanded(2));
            ++index;
        };
        formatReadings(text);
        if (showing)
            for (auto i = index; i < readings.size(); ++i) repaint(readings[i].bounds.expanded(2));
        readings.resize(index);
    }
    template<class Print>
    void formatReadings(const Print& text) const
    {
        const int margin = 32, content = getWidth() - margin * 2;
        const auto health = healthBounds();
        const int footer = health.getBottom();
        text(juce::String::fromUTF8("信号与延迟"), margin + 4, 22, getWidth() - 468, 34, 21, hifi::ink);
        text(phaseLabel, margin + 4, 60, content / 2 - 8, 26, 17, active ? juce::Colour(0xffa6cead) : hifi::ink);
        text(publication, margin + content / 2, 58, content / 2, 22, 13, hifi::muted);
        std::array<juce::String, 4> titles{juce::String::fromUTF8("输入缓冲 · 起播目标"), juce::String::fromUTF8("处理排队"),
            juce::String::fromUTF8("效果延迟 · PDC"), juce::String::fromUTF8("输出周期")};
        if (asioOutput(state)) titles[3] = juce::String::fromUTF8("输出周期 · ASIO 块长");
        double clientHz = 0;
        if (number(state, "outputClientRate", clientHz) && clientHz > 0)
        {
            const auto dither = state["outputDither"];
            juce::String ditherLabel;
            if (state["outputIsFloat"].isBool() && !bool(state["outputIsFloat"]) && dither.isBool()
                && !asioOutput(state))
                ditherLabel = juce::String::fromUTF8(bool(dither) ? " · 整数抖动开启" : " · 整数抖动关闭");
            text(outputStreamLabel(state)
                + juce::String::fromUTF8(" · ") + juce::String(clientHz / 1000, 1) + juce::String::fromUTF8(" kHz · ") + counter(state, "outputValidBits") + "/" + counter(state, "outputContainerBits")
                + " bit" + ditherLabel + (bool(state["renderEverStarted"]) ? juce::String::fromUTF8(" · 已启动") : juce::String::fromUTF8(" · 待确认启动")),
                margin + 4, 87, content - (outputEffects.isVisible() ? 332 : jumpLoopback.isVisible() ? 158 : 4), 20, 12, hifi::muted);
        }
        const auto prefillNote = juce::String::fromUTF8("含采样率转换所需的预读");
        std::array<juce::String, 4> notes{prefillNote, juce::String::fromUTF8("预留给处理进程的固定排队时间"),
            juce::String::fromUTF8("含插件报告的延迟与过采样滤波延迟"), juce::String::fromUTF8("设备协商周期")};
        if (asioOutput(state)) notes[3] = juce::String::fromUTF8("声卡驱动采用的块长");
        else
        {
            const auto requested = state["requestedOutputPeriodFrames"], actual = state["actualPeriodFrames"];
            if (requested.isInt() && actual.isInt() && int(requested) > 0 && int(actual) > 0 && requested != actual)
                notes[3] = juce::String::fromUTF8("请求 ") + requested.toString() + juce::String::fromUTF8(" 帧 · ") + notes[3];
            double bufferFrames = 0;
            if (number(state, "renderBufferFrames", bufferFrames) && bufferFrames > 0)
                notes[3] = juce::String::fromUTF8("缓冲容量 ") + counter(state, "renderBufferFrames")
                    + juce::String::fromUTF8(" 帧 · ") + notes[3];
        }
        double fixedFuture = 0, rawHz = 0;
        if (bool(state["fixedSrcActive"]) && number(state, "fixedFirstOutputRequiredRawFrames", fixedFuture)
            && number(state, "inputRate", rawHz) && rawHz > 0)
            notes[0] = juce::String::fromUTF8("含固定转换支撑 ") + juce::String(fixedFuture * 1000 / rawHz, 2)
                + juce::String::fromUTF8(" ms · 非实测延迟");
        const auto reference = state["clockStartupReferenceInputFrames"];
        double inputHz = 0;
        if (int(state["clockStartupReferenceState"]) == 1 && (reference.isInt() || reference.isInt64() || reference.isDouble())
            && std::isfinite(double(reference)) && number(state, "inputRate", inputHz) && inputHz > 0)
        {
            const double milliseconds = double(reference) * 1000.0 / inputHz;
            notes[0] = juce::String::fromUTF8(int(state["clockStartupReferenceMode"]) == 3 ? "时钟跟踪启动偏移 "
                : int(state["clockStartupReferenceMode"]) == 2 ? "启动缓冲偏移 " : "时钟参考偏移 ") + (milliseconds >= 0 ? "+" : "")
                + juce::String(milliseconds, 2) + juce::String::fromUTF8(" ms · 非实测延迟");
        }
        if ((bool(state["retainStartupReserve"]) || bool(state["experimentalClockRate"])) && int(state["clockStartupReferenceMode"]) == 0)
        {
            const auto excluded = uint32_t(int(state["clockStartupReserveExclusion"]));
            notes[0] = juce::String::fromUTF8(excluded & 64 ? "未采用额外缓冲 · 启动时有缺口"
                : excluded & 16 ? "未采用额外缓冲 · 采集包不连续"
                : excluded & 32 ? "未采用额外缓冲 · 采集分包变化"
                : excluded & 4 ? "未采用额外缓冲 · 入口余量不足"
                : excluded & 2 ? "未采用额外缓冲 · 目标余量不足"
                : excluded & 1 ? "未采用额外缓冲 · 启动偏移超限"
                : excluded & 8 ? "未采用额外缓冲 · 缓冲变化较大"
                : !active || !state.hasProperty("clockStartupReserveExclusion") ? "额外启动缓冲 · 未采用"
                : int(state["clockStartupReserveObservedOutputFrames"]) > 0 ? "额外启动缓冲 · 尚未采用"
                : "额外启动缓冲 · 等待稳定采集包");
        }
        const auto* startupPrefillKey = state.hasProperty("startupPrefillFrames") ? "startupPrefillFrames" : "prefillFrames";
        std::array<Reading, 4> values{duration(state, startupPrefillKey, "inputRate"), duration(state, "workerReserveFrames", "outputRate"),
            duration(state, "workerLatencyFrames", "workerPreparedRate"), duration(state, "actualPeriodFrames", "outputClientRate", false)};
        const auto streamLatency = wasapiOutputStreamLatency(state);
        if (streamLatency.isNotEmpty())
        {
            double bufferFrames = 0;
            if (number(state, "renderBufferFrames", bufferFrames) && bufferFrames > 0)
                values[3].detail += juce::String::fromUTF8(" · 缓冲 ") + counter(state, "renderBufferFrames") + juce::String::fromUTF8(" 帧");
            notes[3] = streamLatency;
        }
        const auto queue = currentInputQueue(state, active);
        if (queue.value.isNotEmpty())
        {
            titles[0] = juce::String::fromUTF8(state["clockFrameUnit"] == juce::var("converted-input")
                ? "输入缓冲 · 转换后排队" : "输入缓冲 · 当前排队");
            const auto prefillDuration = values[0].value;
            values[0] = queue;
            if (prefillDuration != juce::String::fromUTF8("— ms"))
                notes[0] = juce::String::fromUTF8("起播预填充 ") + prefillDuration
                    + (notes[0] == prefillNote ? juce::String() : juce::String::fromUTF8(" · ") + notes[0]);
            else if (notes[0] == prefillNote)
                notes[0] = juce::String::fromUTF8("最近处理块的缓冲读数");
            if (state.hasProperty("startupPrefillFrames") && state["startupPrefillFrames"] != state["prefillFrames"])
                values[0].detail += juce::String::fromUTF8(" · 目标 ") + duration(state, "prefillFrames", "inputRate").value;
        }
        for (int i = 0; i < 4; ++i)
        {
            const auto box = readoutBounds(i);
            const int x = box.getX() + 17, y = box.getY(), width = box.getWidth() - 34;
            text(titles[size_t(i)], x, y + 6, width - (i == 0 && inputPrefill.isVisible() ? 116 : 0), 22, 14, hifi::muted);
            text(values[size_t(i)].value, x, y + 29, width, 34, 27, hifi::accent);
            text(values[size_t(i)].detail, x, y + 64, width, 21, 13, hifi::ink);
            text(notes[size_t(i)], x, y + 86, width, 21, 13, hifi::muted);
        }
        const int encodingWidth = content - (reviewOutput.isVisible() ? 132 : 0);
        const auto encoding = outputEncodingLine();
        text(encoding, margin + 4, 380, encodingWidth - 8, 22, 13, hifi::ink);
        if (bool(state["experimentalClockRate"]))
            text(clockTrackingStatus(state), margin + 4, 404, content - 8, 19, 12, hifi::muted);
        text(juce::String::fromUTF8("各段时间有重叠，请勿相加。数字往返延迟需单独回采。"),
             margin + 4, 424, content - 8, 20, 12, hifi::muted);
        if (recovery.isVisible())
        {
            text(AudioRecovery::describe(state).title, margin + 18, 456, content - 36, 24, 16, hifi::accent);
            text(juce::String::fromUTF8("读数已保留。停止处理后，可在系统输出页检查设备。"), margin + 4, footer + 2, content - 8, 20, 12, hifi::muted);
            return;
        }
        const juce::StringArray clockPhases{juce::String::fromUTF8("未准备"), juce::String::fromUTF8("等待填充"), juce::String::fromUTF8("运行"),
            juce::String::fromUTF8("欠载"), juce::String::fromUTF8("溢出"), juce::String::fromUTF8("调用异常")};
        double clockPhase = 0;
        const auto clockLabel = number(state, "clockStatus", clockPhase) && clockPhase < clockPhases.size() && std::floor(clockPhase) == clockPhase
            ? clockPhases[int(clockPhase)] : juce::String::fromUTF8("无状态");
        auto transportTitle = juce::String::fromUTF8("缓冲与时钟  · ") + clockLabel;
        if (bool(state["capturePrepared"]) && bool(state["inputExclusive"]))
            transportTitle += juce::String::fromUTF8(" · 独占输入 PCM") + counter(state, "inputValidBits")
                + juce::String::fromUTF8(" · ") + counter(state, "actualInputPeriodFrames") + juce::String::fromUTF8(" 帧");
        text(transportTitle, margin + 18, 452, content - 36, 23, 14, hifi::accent);
        juce::String correction = juce::String::fromUTF8("— ppm");
        const auto ppm = state["clockCorrectionPpm"];
        if ((ppm.isDouble() || ppm.isInt() || ppm.isInt64()) && std::isfinite(double(ppm))) correction = juce::String(double(ppm), 1) + " ppm";
        const auto fill = inputBufferOccupancy(state);
        const auto pressure = active ? inputBufferPressure(state) : Reading{};
        const auto beforeRender = state["discontinuitiesBeforeRenderStart"];
        const auto allDiscontinuities = state["discontinuities"];
        const bool splitDiscontinuities = (beforeRender.isInt() || beforeRender.isInt64())
            && (allDiscontinuities.isInt() || allDiscontinuities.isInt64())
            && juce::int64(beforeRender) >= 0 && juce::int64(beforeRender) <= juce::int64(allDiscontinuities);
        auto discontinuityCount = splitDiscontinuities
            ? juce::String::fromUTF8("前 ") + juce::String(juce::int64(beforeRender))
                + juce::String::fromUTF8(" · 后 ") + juce::String(juce::int64(allDiscontinuities) - juce::int64(beforeRender))
            : counter(state, "discontinuities");
        const auto firstPacketFlag = state["firstCapturePacketDiscontinuity"];
        const bool flaggedFirstPacket = firstPacketFlag.isBool() && bool(firstPacketFlag);
        const bool firstPacketOnly = flaggedFirstPacket && splitDiscontinuities && juce::int64(allDiscontinuities) == 1;
        if (flaggedFirstPacket)
        {
            if (firstPacketOnly)
                discontinuityCount = juce::String::fromUTF8("仅首包 · 后续 0");
            else
                discontinuityCount += juce::String::fromUTF8("（含首包）");
        }
        const std::array<juce::String, 4> labels{bool(state["fixedSrcActive"])
                ? juce::String::fromUTF8("转换后缓冲 / 时钟补偿") : juce::String::fromUTF8("入口缓冲占用 / 时钟补偿"), juce::String::fromUTF8("处理超时 / 迟到丢弃"),
            juce::String::fromUTF8(splitDiscontinuities && !firstPacketOnly ? "入口不连续 · 输出启动前后 / 时间戳异常" : "入口不连续 / 时间戳异常"),
            juce::String::fromUTF8("整数转换削波 / 转换失败")};
        const std::array<juce::String, 4> counts{fill + "  /  " + correction,
            counter(state, "deadlineMisses") + " / " + counter(state, "lateDropped"),
            discontinuityCount + " / " + counter(state, "timestampErrors"),
            counter(state, "outputClippedSamples") + " / " + counter(state, "conversionFailures")};
        const int lineStep = (health.getHeight() - 33) / 6;
        for (int i = 0; i < 4; ++i)
        {
            const int y = 477 + i * lineStep;
            text(labels[size_t(i)], margin + 18, y, content / 2 - 18, 23, 13, hifi::muted);
            text(counts[size_t(i)], margin + content / 2, y, content / 2 - 18, 23, 14,
                active && ((i == 0 && pressure.value.isNotEmpty())
                    || (i == 1 && (positiveCount(state, "deadlineMisses") || positiveCount(state, "lateDropped")))
                    || (i == 3 && positiveCount(state, "outputClippedSamples"))) ? juce::Colour(0xffe59480) : hifi::ink);
        }
        const auto peaks = renderPeak(state);
        const auto peakColour = [](bool overload) { return overload ? juce::Colour(0xffe59480) : hifi::ink; };
        text(juce::String::fromUTF8("送出前采样峰值"), margin + 18, 477 + 4 * lineStep, content / 2 - 18, 23, 13, hifi::muted);
        text(peaks.sample, margin + content / 2, 477 + 4 * lineStep, content / 2 - 18, 23, 14, peakColour(peaks.sampleOverload));
        text(juce::String::fromUTF8("送出前重建峰值 · 估计"), margin + 18, 477 + 5 * lineStep, content / 2 - 18, 23, 13, hifi::muted);
        text(peaks.reconstructed, margin + content / 2, 477 + 5 * lineStep, content / 2 - 18, 23, 14, peakColour(peaks.reconstructedOverload));
        const auto warning = integrity(state, active);
        if (warning.value.isNotEmpty())
            text(warning.value + juce::String::fromUTF8(warning.value == pressure.value ? " · 当前占用" : " · 本次累计，非此刻发生率"),
                margin + 4, footer + 2, content - 8, 20, 12, hifi::accent);
        else if (const auto idle = idlePause(state); idle.value.isNotEmpty())
            text(idle.value, margin + 4, footer + 2, content - 8, 20, 12, hifi::ink);
        else text(juce::String::fromUTF8("本次声路峰值保持 · 重建采用 8×64 FIR · 位于量化、抖动和 DAC 之前"),
            margin + 4, footer + 2, content - 8, 20, 12, hifi::muted);
        text(juce::String::fromUTF8(asioOutput(state) ? "ASIO 输出块：" : "输出流缓冲容量：") + duration(state, "renderBufferFrames", "outputClientRate").detail
            + juce::String::fromUTF8(" · 实际回调间隔可能不同。"), margin + 4, footer + 22, content - 8, 20, 12, hifi::muted);
    }
    bool firstRun = false;
    struct FirstRunFace
    {
        juce::Rectangle<int> signal, timing, loop;
    };
    FirstRunFace firstRunFace() const
    {
        const int span = getWidth() - 64;
        const int h = (getHeight() - 252) / 2;
        return {{32, 76, span, 76}, {32, 168, span, h}, {32, 180 + h, span, h}};
    }
    void paintFirstRun(juce::Graphics& g) const
    {
        const auto u = [](const char* token) { return juce::String::fromUTF8(token); };
        hifi::rackFace(g, getLocalBounds().reduced(8), hifi::RackRole::lane);
        const auto face = firstRunFace();
        const auto screen = [&](juce::Rectangle<int> box)
        {
            if (g.clipRegionIntersects(box)) hifi::lacquerGlass(g, box.toFloat(), 4.f);
        };
        hifi::screenText(g, u("信号与延迟"), {36, 23, 200, 38}, 21.f, hifi::ink);
        hifi::screenText(g, phaseLabel, {250, 30, getWidth() - 478, 26}, 14.f, hifi::muted);
        screen(face.signal);
        hifi::screenText(g, u("开机后自动显示"), face.signal.withTrimmedLeft(18).withTrimmedTop(9).withHeight(22),
                         13.f, hifi::muted);
        const auto track = face.signal.reduced(18, 0).withTrimmedTop(31).withHeight(33);
        const int cell = (track.getWidth() - 92) / 3;
        int x = track.getX();
        for (const char* caption : {"输入缓冲", "处理排队", "效果延迟", "输出周期"})
        {
            hifi::screenText(g, u(caption), track.withX(x).withWidth(92), 17.f, hifi::ink);
            x += cell;
            if (x >= track.getRight()) break;
            const int y = track.getCentreY();
            g.setColour(hifi::copper.withAlpha(.55f));
            g.drawHorizontalLine(y, float(x - cell + 96), float(x - 24));
            juce::Path end;
            end.startNewSubPath(float(x - 29), float(y - 4));
            end.lineTo(float(x - 24), float(y));
            end.lineTo(float(x - 29), float(y + 4));
            hifi::screenPath(g, end, hifi::copper, 1.4f);
        }
        const auto row = [&](juce::Rectangle<int> box, const char* name, const char* purpose, const char* scope, bool armed)
        {
            screen(box);
            const auto copy = box.reduced(18, 0).withTrimmedRight(212);
            const int mid = box.getCentreY();
            hifi::screenText(g, u(name), copy.withY(mid - 39).withHeight(24), 17.f, armed ? hifi::copper : hifi::ink);
            hifi::screenText(g, u(purpose), copy.withY(mid - 9).withHeight(23), 14.f, hifi::ink);
            hifi::screenText(g, u(scope), copy.withY(mid + 17).withHeight(21), 13.f, hifi::muted);
        };
        const bool armed = recordTiming.getToggleState();
        row(face.timing, armed ? "缓冲短测已就绪" : "检查播放卡顿",
            armed ? "手动开始播放，停止后回到这里查看结果。" : "检查下次播放时，音频能否按时送达。",
            "WASAPI  ·  只记录时间，不保存声音", armed);
        row(face.loop, "测量往返延迟", "用声卡的数字回环测量，可包含已保存的机架。",
            "需要 ASIO 和 Loopback  ·  不含音箱或房间的延迟", false);
    }
    juce::String outputEncodingLine() const
    {
        const auto clientEncoding = state["readoutClientEncoding"].toString();
        if (clientEncoding.isEmpty()) return {};
        const auto deviceEncoding = state["readoutSharedDeviceEncoding"].toString();
        return juce::String::fromUTF8("客户端 ") + clientEncoding + (deviceEncoding.isEmpty() ? juce::String()
            : juce::String::fromUTF8(" · Windows 共享设备（上次查询） ") + deviceEncoding);
    }
    PanelTooltip tooltips{this, 650};
    juce::TextEditor recovery;
    juce::Label samplePath, startupQueue, ducking;
    juce::TextButton recordTiming, openTiming, jumpLoopback, outputEffects, inputPrefill, reviewOutput;
    juce::var state;
    juce::String phaseLabel, publication;
    bool active = false;
};
class SignalInspectorPanel final : public juce::Component
{
public:
    SignalInspectorPanel()
    {
        setComponentID("signal-inspection-panel"); setWantsKeyboardFocus(true);
        inspector.onPageSizeChanged = [this]
        {
            const int offset = viewport.getViewPositionY() - loopback.getY();
            const bool viewingLoop = !statusOnly && loopback.getY() > 0 && offset >= -64;
            layoutStack();
            if (viewingLoop) viewport.setViewPosition(0, loopback.getY() + offset);
        };
        stack.addChildComponent(bufferRuns);
        bufferRuns.onResize = [this] { layoutStack(); };
        stack.addAndMakeVisible(inspector);
        stack.addAndMakeVisible(status);
        stack.addAndMakeVisible(loopback);
        layoutStack();
        viewport.setComponentID("signal-inspection-scroll"); viewport.setViewedComponent(&stack, false);
        viewport.setScrollBarsShown(true, false); viewport.setWantsKeyboardFocus(true);
        viewport.getVerticalScrollBar().setColour(juce::ScrollBar::thumbColourId, hifi::copper.withAlpha(.65f));
        viewport.setScrollOnDragMode(juce::Viewport::ScrollOnDragMode::never);
        addAndMakeVisible(viewport);
        backToReadings.setComponentID("returnFromLoopback");
        backToReadings.setButtonText(juce::String::fromUTF8("↑  返回测量概览"));
        backToReadings.setTooltip(juce::String::fromUTF8("回到运行读数和缓冲短测。保留已选的数字回采通道。"));
        backToReadings.onClick = [this]
        {
            viewport.setViewPosition(0, 0);
            if (viewport.isShowing()) viewport.grabKeyboardFocus();
        };
        stack.addAndMakeVisible(backToReadings);
        inspector.setLoopbackNavigation([this]
        {
            viewport.setViewPosition(0, backToReadings.getY());
            if (viewport.isShowing()) viewport.grabKeyboardFocus();
        });
    }
    ~SignalInspectorPanel() override { viewport.setViewedComponent(nullptr, false); }
    SignalInspector& view() noexcept { return inspector; }
    void rememberBufferRun(const juce::File& directory, const juce::var& run, bool cleanStop,
        const juce::String& requestKey = {})
    {
        if (directory == juce::File() || directory == lastBufferRun || run["outputBackend"] != juce::var("wasapi")
            || run["deadlineTimingExportAttempted"] != juce::var(true) || run["terminal"] != juce::var(true)) return;
        const bool first = lastBufferRun == juce::File();
        lastBufferRun = directory;
        bufferRuns.setPrefillAction({}, {});
        prefillTrials[1] = std::move(prefillTrials[0]);
        prefillTrials[0] = {};
        if (requestKey.isNotEmpty() && cleanStop && run["phase"] == juce::var("stopped")
            && run["captureEverStarted"] == juce::var(true) && run["renderEverStarted"] == juce::var(true)
            && SignalInspector::positiveCount(run, "captureSignalFrames") > 0
            && SignalInspector::positiveCount(run, "renderSignalFrames") > 0
            && SignalInspector::positiveCount(run, "outputSubmissionIntervals") > 0
            && uninterrupted(run))
            prefillTrials[0] = {requestKey, run.clone()};
        bufferRuns.push(run, cleanStop, prefillTrials[0].requestKey);
        if (!first || statusOnly) return;
        const int oldY = viewport.getViewPositionY();
        layoutStack();
        if (oldY > 0) viewport.setViewPosition(0, oldY + bufferRuns.getHeight());
    }
    bool hasPrefillTrials() const { return prefillTrials[0].status.isObject() || prefillTrials[1].status.isObject(); }
    void updatePrefillRecall(const juce::String& requestKey, const std::function<bool(const juce::var&)>& admissible)
    {
        const auto trial = std::find_if(prefillTrials.begin(), prefillTrials.end(), [&](const auto& candidate)
        { return candidate.status.isObject() && candidate.requestKey == requestKey && admissible(candidate.status); });
        const auto status = trial == prefillTrials.end() ? juce::var() : trial->status;
        bufferRuns.setPrefillAction(requestKey, status, trial == prefillTrials.begin() ? 0 : 1);
    }
    void setPrefillRecallAction(std::function<void(juce::String, juce::var)> action)
    { bufferRuns.onRecallPrefill = std::move(action); }
    void setOutputReviewAvailable(bool available, bool periodAvailable, bool refreshing)
    {
        const bool reviewPeriod = available && periodAvailable && bufferRuns.isVisible();
        bufferRuns.setPeriodReviewAvailable(reviewPeriod, refreshing && bufferRuns.isVisible());
        inspector.setOutputReviewAvailable(available && !reviewPeriod);
    }
    void setPeriodReviewAction(std::function<void()> action) { bufferRuns.onReviewPeriod = std::move(action); }
    void setListeningFeedback(const juce::String& text) { status.setText(text); }
    bool showingListeningFeedback() const noexcept { return statusOnly; }
    void revealMeasurements() { showStatusOnly(false); }
    void revealListeningFeedback() { showStatusOnly(true); }
    void refreshLoopbackAvailability()
    {
        if (!loopback.isVisible()) return;
        loopback.refreshAvailability();
        if (statusOnly && !loopback.active()) layoutStack();
    }
    void resized() override
    {
        const int width = juce::jmin(getWidth(), 860 + viewport.getScrollBarThickness());
        viewport.setBounds((getWidth() - width) / 2, 0, width, getHeight());
        layoutStack();
    }
    void paint(juce::Graphics& g) override { g.fillAll(hifi::base); }
    DigitalLoopbackPanel loopback;
    SignalInspector inspector;
private:
    static bool uninterrupted(const juce::var& run)
    {
        for (const auto* key : {"captureError", "renderError", "deadlineMisses", "lateDropped", "outputClippedSamples",
                 "timestampErrors", "conversionFailures", "captureRecoveries", "captureConcealedFrames", "clockInsertedOutputFrames"})
        {
            const auto value = run[key];
            if (!(value.isInt() || value.isInt64()) || juce::int64(value) != 0) return false;
        }
        const auto count = run["discontinuities"];
        return (count.isInt() || count.isInt64())
            && juce::int64(count) == (run["firstCapturePacketDiscontinuity"] == juce::var(true) ? 1 : 0);
    }

    void showStatusOnly(bool requested)
    {
        statusOnly = requested;
        layoutStack();
        viewport.setViewPosition(0, 0);
    }

    void layoutStack()
    {
        const int width = viewport.getWidth() - viewport.getScrollBarThickness();
        if (width <= 0) return;
        const bool first = inspector.waitingForFirstRun();
        status.setVisible(statusOnly || !first);
        backToReadings.setVisible(!statusOnly);
        const bool showLoopback = !statusOnly || loopback.active();
        inspector.setVisible(!statusOnly);
        loopback.setVisible(showLoopback);
        bufferRuns.setVisible(!statusOnly && lastBufferRun != juce::File());
        if (statusOnly)
        {
            const int statusHeight = juce::jmax(244, juce::jmin(370, viewport.getHeight() - 12));
            status.setBounds(0, 0, width, statusHeight);
            if (showLoopback) loopback.setBounds(0, statusHeight + 6, width, 444);
            stack.setSize(width, showLoopback ? loopback.getBottom() : statusHeight);
            return;
        }
        const int offset = bufferRuns.isVisible() ? bufferRuns.preferredHeight() : 0;
        const auto height = first ? juce::jlimit(454, 620, viewport.getHeight()) : 750;
        bufferRuns.setBounds(0, 0, width, offset);
        inspector.setBounds(0, offset, width, height);
        const auto afterFace = inspector.getBottom() + 6;
        if (!first) status.setBounds(0, afterFace, width, 244);
        const auto jumpY = first ? afterFace : status.getBottom() + 6;
        backToReadings.setBounds(26, jumpY, 168, 36);
        loopback.setBounds(0, jumpY + 42, width, 444);
        stack.setSize(width, loopback.getBottom());
    }
    class BufferRuns final : public juce::Component, public juce::SettableTooltipClient
    {
    public:
        int preferredHeight() const noexcept { return details.getToggleState() ? 365 : 202; }
        std::function<void()> onResize;
        BufferRuns()
        {
            setComponentID("recorded-buffer-runs"); setTitle(juce::String::fromUTF8("缓冲短测"));
            addAndMakeVisible(details);
            details.setComponentID("buffer-run-details");
            details.setClickingTogglesState(true);
            details.setWantsKeyboardFocus(true);
            details.setButtonText(juce::String::fromUTF8("详细读数 ▾"));
            details.setTooltip(juce::String::fromUTF8("查看采样率、实际输出周期、处理延迟和异常计数。"));
            details.onClick = [this]
            {
                details.setButtonText(juce::String::fromUTF8(details.getToggleState() ? "收起读数 ▴" : "详细读数 ▾"));
                if (onResize) onResize();
            };
            addChildComponent(recallPrefill);
            recallPrefill.setComponentID("recallMeasuredPrefill");
            recallPrefill.setWantsKeyboardFocus(true);
            recallPrefill.setTooltip(juce::String::fromUTF8("恢复这一轮测过的入口预填充。应用后需重新准备接线。"));
            recallPrefill.onClick = [this]
            {
                if (recallPrefill.isVisible() && onRecallPrefill) onRecallPrefill(prefillRequestKey, prefillStatus);
            };
            addChildComponent(reviewPeriod);
            reviewPeriod.setComponentID("review-measured-output-period");
            reviewPeriod.setButtonText(juce::String::fromUTF8("调整输出周期…"));
            reviewPeriod.setTooltip(juce::String::fromUTF8("打开系统接线并定位到输出周期。确认前保持现有设置。"));
            reviewPeriod.onClick = [this] { if (reviewPeriod.isVisible() && reviewPeriod.isEnabled() && onReviewPeriod) onReviewPeriod(); };
        }
        void resized() override
        {
            details.setBounds(getWidth() - 138, 17, 106, 29);
            reviewPeriod.setBounds(details.getX() - 146, 17, 136, 29);
            auto face = faceBounds(recallIndex);
            recallPrefill.setBounds(face.getRight() - 144, face.getY() + 7, 132, 28);
        }
        void setPeriodReviewAvailable(bool available, bool refreshing)
        {
            // Keep the hit area stationary during a stopped endpoint refresh.
            reviewPeriod.setEnabled(!refreshing);
            if (refreshing) return;
            if (reviewPeriod.isVisible() == available) return;
            reviewPeriod.setVisible(available);
            resized();
            repaint(150, 16, getWidth() - 182, 31);
        }
        void setPrefillAction(const juce::String& requestKey, juce::var status, int index = 0)
        {
            const bool available = status.isObject();
            const int nextIndex = available ? index : 0;
            prefillRequestKey = available ? requestKey : juce::String();
            prefillStatus = std::move(status);
            if (available)
            {
                const auto caption = juce::String::fromUTF8("恢复 ") + prefillStatus["prefillFrames"].toString()
                    + juce::String::fromUTF8(" 帧");
                if (recallPrefill.getButtonText() != caption)
                { recallPrefill.setButtonText(caption); recallPrefill.setTitle(caption); }
            }
            if (recallPrefill.isVisible() == available && recallIndex == nextIndex) return;
            recallIndex = nextIndex;
            recallPrefill.setVisible(available);
            resized();
            repaint();
        }
        std::function<void(juce::String, juce::var)> onRecallPrefill;
        std::function<void()> onReviewPeriod;
        void push(const juce::var& run, bool cleanStop, const juce::String& requestKey)
        {
            auto counter = [&](const char* key)
            {
                return SignalInspector::counter(run, key);
            };
            auto& old = readings[1];
            old = std::move(readings[0]);
            auto& latest = readings[0];
            latest = {};
            latest.target = juce::String::fromUTF8("入口缓冲  ") + counter("prefillFrames") + juce::String::fromUTF8(" 帧");
            const auto mode = run["outputMode"].toString();
            const auto input = run["captureEverStarted"] != juce::var(true) ? "入口未确认"
                : run["inputExclusive"] == juce::var(true) ? "独占录音" : run["sourceMode"] == juce::var("loopback")
                ? "播放回采" : run["inputExclusive"] == juce::var(false) ? "共享录音" : "入口未确认";
            latest.configuration = juce::String::fromUTF8(input) + juce::String::fromUTF8(" → ")
                + juce::String::fromUTF8(mode == "exclusive" ? "独占输出" : mode == "shared-raw" ? "共享 RAW" : "共享输出")
                + "  ·  " + counter("outputClientRate") + " Hz";
            if (SignalInspector::positiveCount(run, "outputValidBits") && SignalInspector::positiveCount(run, "outputContainerBits")
                && run["outputIsFloat"].isBool())
            {
                latest.configuration += bool(run["outputIsFloat"]) ? "  ·  Float " : "  ·  PCM ";
                latest.configuration += counter("outputValidBits");
                if (run["outputContainerBits"] != run["outputValidBits"])
                    latest.configuration += "/" + counter("outputContainerBits");
            }
            const auto requested = SignalInspector::positiveCount(run, "requestedOutputPeriodFrames");
            const auto actual = SignalInspector::positiveCount(run, "actualPeriodFrames");
            latest.buffers = juce::String::fromUTF8("协商周期 ") + (actual > 0 ? juce::String(actual) : juce::String::fromUTF8("—"))
                + juce::String::fromUTF8(" 帧");
            if (requested > 0 && requested != actual)
                latest.buffers += juce::String::fromUTF8("（请求 ") + juce::String(requested) + juce::String::fromUTF8("）");
            const auto periodTime = SignalInspector::duration(run, "actualPeriodFrames", "outputClientRate", false);
            latest.buffers += "  /  " + periodTime.value;
            const auto processing = SignalInspector::duration(run, "workerLatencyFrames", "workerPreparedRate");
            const bool rendered = run["renderEverStarted"] == juce::var(true);
            const auto output = SignalInspector::duration(run, "renderBufferFrames", "outputClientRate", false);
            latest.latency = juce::String::fromUTF8("处理链延迟 ")
                + (rendered ? processing.value : juce::String::fromUTF8("—"))
                + juce::String::fromUTF8("  ·  输出缓冲容量 ")
                + (rendered ? output.value : juce::String::fromUTF8("—"));
            double samples = 0, queueMean = 0, queueMax = 0;
            latest.queueMean = 0;
            if (SignalInspector::number(run, "inputQueueObservations", samples) && samples >= 1
                && SignalInspector::number(run, "inputQueueMeanMs", queueMean) && queueMean > 0
                && SignalInspector::number(run, "inputQueueMaxMs", queueMax) && queueMax + 1e-9 >= queueMean)
            {
                latest.queueMean = queueMean;
                latest.queuePeak = queueMax;
                latest.mean = juce::String(queueMean, 2) + " ms";
                latest.peak = juce::String::fromUTF8("峰值  ") + juce::String(queueMax, 2) + " ms";
                latest.inputQueue = juce::String::fromUTF8("实际入口排队  平均 ") + juce::String(queueMean, 2)
                    + juce::String::fromUTF8(" ms  ·  峰值 ") + juce::String(queueMax, 2) + " ms";
            }
            else
                latest.inputQueue = juce::String::fromUTF8("实际入口排队 · 未记录");
            double intervals = 0, average = 0, longest = 0;
            if (SignalInspector::number(run, "outputSubmissionIntervals", intervals) && intervals >= 1
                && SignalInspector::number(run, "outputSubmissionMeanMs", average) && average > 0
                && SignalInspector::number(run, "outputSubmissionLongestMs", longest) && longest + 1e-9 >= average)
            {
                latest.cadence = juce::String::fromUTF8("提交间隔  平均 ") + juce::String(average, 2)
                    + juce::String::fromUTF8(" ms  ·  最长 ") + juce::String(longest, 2) + " ms";
                latest.duration = juce::String(average * intervals / 1000.0, 1) + juce::String::fromUTF8(" 秒  ·  ")
                    + counter("outputSubmissionIntervals") + juce::String::fromUTF8(" 个间隔");
            }
            else
            {
                latest.cadence = juce::String::fromUTF8("提交间隔 · 样本不足");
                latest.duration.clear();
            }
            double discontinuities = 0;
            const bool hasCount = SignalInspector::number(run, "discontinuities", discontinuities)
                && std::floor(discontinuities) == discontinuities;
            const auto firstPacket = run["firstCapturePacketDiscontinuity"];
            const bool flaggedFirstPacket = firstPacket.isBool() && bool(firstPacket);
            const double afterFirst = discontinuities - (flaggedFirstPacket ? 1 : 0);
            latest.captureWarning = hasCount && afterFirst > 0;
            auto capture = juce::String::fromUTF8("采集不连续 ");
            if (!hasCount || afterFirst < 0) capture += juce::String::fromUTF8("未记录");
            else if (!flaggedFirstPacket) capture += counter("discontinuities") + juce::String::fromUTF8(" 次");
            else if (afterFirst == 0) capture += juce::String::fromUTF8("仅首包");
            else capture += juce::String::fromUTF8("首包 + 后续 ") + juce::String(afterFirst, 0) + juce::String::fromUTF8(" 次");
            const bool timed = latest.duration.isNotEmpty();
            if (timed) latest.duration += juce::String::fromUTF8("  ·  ");
            latest.duration += capture;
            latest.integrity = juce::String::fromUTF8("处理超时 ") + counter("deadlineMisses") + juce::String::fromUTF8(" 次  ·  入口补帧 ")
                + counter("captureConcealedFrames") + juce::String::fromUTF8("  ·  欠供给补样 ") + counter("clockInsertedOutputFrames");
            latest.outputIntegrity = juce::String::fromUTF8("迟到丢弃 ") + counter("lateDropped") + juce::String::fromUTF8(" 块  ·  输出削波 ")
                + counter("outputClippedSamples") + juce::String::fromUTF8(" 样本");
            latest.outputWarning = SignalInspector::positiveCount(run, "lateDropped") > 0
                || SignalInspector::positiveCount(run, "outputClippedSamples") > 0;
            latest.issue = !cleanStop || run["phase"] == juce::var("faulted") ? juce::String::fromUTF8("异常结束")
                : SignalInspector::positiveCount(run, "outputClippedSamples") ? juce::String::fromUTF8("输出削波")
                : SignalInspector::positiveCount(run, "lateDropped") ? juce::String::fromUTF8("处理丢块")
                : SignalInspector::positiveCount(run, "deadlineMisses") ? juce::String::fromUTF8("处理超时")
                : SignalInspector::positiveCount(run, "clockInsertedOutputFrames") ? juce::String::fromUTF8("入口供给不足")
                : SignalInspector::positiveCount(run, "captureConcealedFrames") ? juce::String::fromUTF8("入口补帧")
                : latest.captureWarning ? juce::String::fromUTF8("输入不连续")
                : (SignalInspector::positiveCount(run, "captureRecoveries") || SignalInspector::positiveCount(run, "timestampErrors")
                    || SignalInspector::positiveCount(run, "conversionFailures") || int(run["renderError"]) || int(run["captureError"]))
                    ? juce::String::fromUTF8("声路异常") : juce::String();
            const bool measured = run["phase"] == juce::var("stopped") && uninterrupted(run)
                && run["captureEverStarted"] == juce::var(true) && rendered && latest.queueMean > 0
                && timed;
            latest.confirmed = measured && latest.issue.isEmpty() && SignalInspector::positiveCount(run, "captureSignalFrames")
                && SignalInspector::positiveCount(run, "renderSignalFrames");
            latest.summary = latest.issue.isNotEmpty() ? latest.issue
                : !measured ? juce::String::fromUTF8("记录不完整")
                : latest.confirmed ? juce::String::fromUTF8("未记录异常") : juce::String::fromUTF8("未确认声音");
            latest.period = juce::String::fromUTF8("输出周期  ") + periodTime.value;
            if (run["sharedCaptureTimedPolls"].isInt() || run["sharedCaptureTimedPolls"].isInt64())
                latest.polling = juce::String::fromUTF8("定时检查 ") + counter("sharedCaptureTimedPolls")
                    + juce::String::fromUTF8(" 次  ·  读取 ") + counter("sharedCaptureTimedFrames") + juce::String::fromUTF8(" 帧");
            comparison = compareSettings(previous, run);
            queueChange.clear();
            if (comparison.onlyPrefillChanged && requestKey.isNotEmpty() && requestKey == previousRequestKey
                && latest.confirmed && old.confirmed)
            {
                const auto delta = latest.queueMean - old.queueMean;
                queueChange = juce::String::fromUTF8("入口排队较上次 ") + (std::abs(delta) < .005
                    ? juce::String("0.00") : (delta > 0 ? "+" : "") + juce::String(delta, 2)) + " ms";
            }
            previousRequestKey = requestKey;
            previous = run.clone();
            const auto detail = queueChange.isNotEmpty() ? queueChange + "\n" + comparison.value
                + juce::String::fromUTF8("\n比较两轮处理前的平均排队。重复短测时请保持音源和调音一致。") : comparison.value;
            setTooltip(detail);
            latest.bufferSettings = juce::String::fromUTF8("入口预填 ") + counter("prefillFrames")
                + juce::String::fromUTF8(" 帧  ·  处理余量 ") + counter("workerReserveFrames") + juce::String::fromUTF8(" 帧");
            auto describe = [](const Reading& r)
            { return r.summary + "\n" + r.configuration + "\n" + r.buffers + "\n" + r.bufferSettings + "\n" + r.inputQueue + "\n" + r.latency + "\n" + r.cadence
                + "\n" + r.duration + "\n" + r.integrity + "\n" + r.outputIntegrity
                + (r.polling.isEmpty() ? juce::String() : "\n" + r.polling); };
            setDescription((detail.isNotEmpty() ? detail + "\n" : juce::String())
                + juce::String::fromUTF8("最近一次\n") + describe(latest)
                + (old.configuration.isNotEmpty() ? juce::String::fromUTF8("\n上一次\n") + describe(old) : juce::String()));
            resized();
            repaint();
        }
        void paint(juce::Graphics& g) override
        {
            g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
            hifi::label(g, juce::String::fromUTF8("缓冲短测"), {32, 19, 112, 26}, 18, hifi::accent);
            const auto warning = juce::Colour(0xffe59480);
            const int right = (reviewPeriod.isVisible() ? reviewPeriod.getX() : details.getX()) - 10;
            const juce::Rectangle<int> comparisonBounds{138, 20, juce::jmax(0, right - 138), 24};
            const bool comparable = queueChange.isNotEmpty();
            if (comparable) hifi::screenText(g, queueChange, comparisonBounds, 15, hifi::ink);
            else hifi::label(g, comparison.value.isEmpty() ? juce::String::fromUTF8("入口排队不含处理和输出延迟") : comparison.value,
                comparisonBounds, 13, comparison.warning ? warning : hifi::muted);
            const int columns = readings[1].configuration.isEmpty() ? 1 : 2;
            const auto scale = juce::jmax(readings[0].queuePeak, readings[1].queuePeak);
            for (int i = 0; i < columns; ++i)
            {
                const auto& reading = readings[size_t(i)];
                const auto face = faceBounds(i);
                if (!g.clipRegionIntersects(face)) continue;
                hifi::inset(g, face);
                const auto x = face.getX() + 14, y = face.getY(), w = face.getWidth() - 28;
                const auto title = juce::String::fromUTF8(i == 0 ? "最近一次   " : "上一次   ") + reading.target;
                const auto titleWidth = w - (recallPrefill.isVisible() && i == recallIndex ? 142 : 0);
                hifi::screenText(g, title, {x, y + 8, titleWidth, 26}, 14, hifi::accent);
                hifi::label(g, juce::String::fromUTF8("平均排队"), {x, y + 42, 63, 30}, 13, hifi::muted);
                const int peakWidth = juce::jmin(145, w / 3);
                hifi::screenText(g, reading.mean.isEmpty() ? juce::String::fromUTF8("未记录") : reading.mean,
                    {x + 66, y + 39, w - 71 - peakWidth, 36}, reading.mean.isEmpty() ? 15.f : 23.f, hifi::ink);
                hifi::screenText(g, reading.peak, {x + w - peakWidth, y + 43, peakWidth, 29},
                    13, hifi::muted, juce::Justification::centredRight);
                if (comparable && scale > 0)
                {
                    // The two meters share a time axis. The marker shows peak, not a target.
                    const auto bar = juce::Rectangle<int>(x, y + 80, w, 5);
                    g.setColour(hifi::ink.withAlpha(.12f));
                    g.fillRect(bar);
                    g.setColour(hifi::accent.withAlpha(.82f));
                    g.fillRect(bar.withWidth(juce::roundToInt(w * reading.queueMean / scale)));
                    g.setColour(hifi::ink);
                    g.fillRect(x + juce::roundToInt((w - 2) * reading.queuePeak / scale), y + 78, 2, 9);
                }
                else
                {
                    g.setColour(hifi::ink.withAlpha(.13f));
                    g.fillRect(x, y + 82, w, 1);
                }
                const auto tint = reading.issue.isNotEmpty() ? warning : reading.confirmed ? juce::Colour(0xff89d2b5) : hifi::muted;
                g.setColour(tint.withAlpha(.18f)); g.fillEllipse(float(x), float(y + 100), 12.f, 12.f);
                g.setColour(tint); g.fillEllipse(float(x + 3), float(y + 103), 6.f, 6.f);
                hifi::screenText(g, reading.summary, {x + 18, y + 94, w / 2 - 18, 24}, 13, tint);
                hifi::screenText(g, reading.period, {x + w / 2, y + 94, w / 2, 24}, 13, hifi::muted, juce::Justification::centredRight);
                if (!details.getToggleState()) continue;
                int top = y + 126;
                const auto line = [&](const juce::String& value, juce::Colour tintColour)
                {
                    if (value.isEmpty()) return;
                    hifi::screenText(g, value, {x, top, w, 18}, 13, tintColour);
                    top += 18;
                };
                line(reading.configuration, hifi::ink);
                line(reading.buffers, hifi::muted);
                line(reading.bufferSettings, hifi::muted);
                line(reading.latency, hifi::ink);
                line(reading.cadence, hifi::ink);
                line(reading.duration, reading.captureWarning ? warning : hifi::muted);
                line(reading.integrity, reading.issue.isNotEmpty() ? warning : hifi::ink);
                line(reading.outputIntegrity, reading.outputWarning ? warning : hifi::muted);
                line(reading.polling, hifi::muted);
            }
        }
    private:
        juce::Rectangle<int> faceBounds(int index) const
        {
            const int columns = readings[1].configuration.isEmpty() ? 1 : 2;
            const int w = (getWidth() - 64 - 12 * (columns - 1)) / columns;
            return {32 + index * (w + 12), 50, w, preferredHeight() - 70};
        }
        struct Comparison
        {
            juce::String value;
            bool warning = false;
            bool onlyPrefillChanged = false;
        };
        static Comparison compareSettings(const juce::var& older, const juce::var& newer)
        {
            if (!older.isObject()) return {};
            const auto opened = [](const juce::var& status)
            {
                return status["captureEverStarted"] == juce::var(true) && status["renderEverStarted"] == juce::var(true);
            };
            if (!opened(older) || !opened(newer))
                return {juce::String::fromUTF8("有一轮未确认采集或输出 · 对比条件不完整"), true};
            const struct
            {
                const char* label;
                std::initializer_list<const char*> keys;
            } groups[] = {
                {"设备", {"sourceId", "outputId"}},
                {"接收或输出模式", {"sourceMode", "inputExclusive", "outputMode"}},
                {"采样率", {"inputRate", "outputClientRate"}},
                {"输入或输出格式", {"inputValidBits", "inputContainerBits", "inputIsFloat",
                    "outputValidBits", "outputContainerBits", "outputIsFloat"}},
                {"转换设置", {"outputDither", "highQualitySrc", "fixedSrcActive"}},
                {"入口缓冲", {"inputPeriodFrames", "actualInputPeriodFrames"}},
                {"输出周期", {"requestedOutputPeriodFrames", "actualPeriodFrames", "renderBufferFrames"}},
                {"入口预填", {"prefillFrames"}},
                {"处理余量", {"workerReserveFrames"}}
            };
            juce::StringArray changed;
            bool incomplete = false;
            const auto reported = [](const juce::var& field)
            {
                if (field.isString()) return field.toString().isNotEmpty();
                return field.isBool() || field.isInt() || field.isInt64();
            };
            for (const auto& group : groups)
            {
                bool differs = false;
                for (const auto* key : group.keys)
                {
                    const auto a = older[key], b = newer[key];
                    if (reported(a) && reported(b)) differs |= a != b;
                    else incomplete = true;
                }
                if (differs) changed.add(juce::String::fromUTF8(group.label));
            }
            if (changed.isEmpty())
                return {juce::String::fromUTF8(incomplete ? "部分设置未记录" : "已记录的声路设置相同"), incomplete};
            return {juce::String::fromUTF8("设置变化 · ") + changed.joinIntoString(juce::String::fromUTF8("、"))
                + (incomplete ? juce::String::fromUTF8(" · 部分未记录") : juce::String()), changed.size() > 1 || incomplete,
                changed.size() == 1 && !incomplete && older["prefillFrames"] != newer["prefillFrames"]};
        }
        struct Reading
        {
            juce::String configuration, buffers, bufferSettings, inputQueue, latency, cadence, duration, integrity, outputIntegrity;
            double queueMean = 0;
            juce::String target, mean, peak, period, issue, summary, polling;
            double queuePeak = 0;
            bool captureWarning = false, outputWarning = false, confirmed = false;
        };
        std::array<Reading, 2> readings;
        int recallIndex = 0;
        juce::TextButton recallPrefill, reviewPeriod, details;
        juce::String prefillRequestKey;
        juce::String previousRequestKey, queueChange;
        juce::var prefillStatus;
        juce::var previous;
        Comparison comparison;
    } bufferRuns;
    juce::File lastBufferRun;
    bool statusOnly = false;
    juce::TextButton backToReadings;
    struct PrefillTrial { juce::String requestKey; juce::var status; };
    std::array<PrefillTrial, 2> prefillTrials;
public:
    class StatusReadout final : public juce::Component
    {
    public:
        StatusReadout()
        {
            setComponentID("listening-status-readout");
            text.setComponentID("listening-status-details");
            text.setTitle(juce::String::fromUTF8("当前状态与处理建议"));
            text.setMultiLine(true); text.setReadOnly(true); text.setScrollbarsShown(true);
            text.setEscapeAndReturnKeysConsumed(false);
            text.setFont(juce::Font(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(), 14.f, juce::Font::plain)));
            text.setColour(juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
            text.setColour(juce::TextEditor::textColourId, hifi::ink);
            text.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
            halo.setShadowProperties(juce::DropShadow(hifi::ink.withAlpha(.16f), 2, {0, 0}));
            text.setComponentEffect(&halo); addAndMakeVisible(text);
        }
        ~StatusReadout() override { text.setComponentEffect(nullptr); }
        void setText(const juce::String& next)
        {
            // Identical timer publications preserve caret, selection and scroll.
            if (text.getText() != next) text.setText(next, false);
        }
        void resized() override { text.setBounds(36, 58, getWidth() - 72, getHeight() - 80); }
        void paint(juce::Graphics& g) override
        {
            g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
            hifi::screenText(g, juce::String::fromUTF8("当前状态与处理建议"), {36, 22, getWidth() - 72, 28}, 17.f, hifi::accent);
        }
        juce::TextEditor text;
    private:
        juce::DropShadowEffect halo;
    } status;
    juce::Component stack;
    juce::Viewport viewport;
};
class SignalInspectorWindow final : public juce::DocumentWindow
{
public:
    SignalInspectorWindow() : DocumentWindow(juce::String::fromUTF8("YourRack · 信号与延迟"), hifi::base, closeButton)
    { setUsingNativeTitleBar(true); setContentOwned(new SignalInspector(), true); centreWithSize(860, 754); }
    SignalInspector& view() const { return *static_cast<SignalInspector*>(getContentComponent()); }
    void closeButtonPressed() override { setVisible(false); }
};
}
