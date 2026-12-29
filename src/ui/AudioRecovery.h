#pragma once
#include "transport/WasapiSessionError.h"
#include <juce_core/juce_core.h>
#include <cstdint>

namespace aura
{
// Presentation only: explain the first published failure, without changing
// device state, retry policy or the route's original reason/HRESULT.
struct AudioRecovery
{
    juce::String title, action;
    bool offerLargerBuffer = false;
    enum class SessionFormatChange { none, input, output };
    static SessionFormatChange sessionFormatChange(const juce::var& status)
    {
        const auto reason = status["reason"].toString();
        const auto error = status["error"];
        if (!(error.isInt() || error.isInt64()) || juce::int64(error) != transport::wasapiSessionFormatChanged)
            return SessionFormatChange::none;
        if (reason == "capture-fault" && status["captureError"].equalsWithSameType(error)) return SessionFormatChange::input;
        if (reason == "render-fault" && status["renderError"].equalsWithSameType(error)) return SessionFormatChange::output;
        return SessionFormatChange::none;
    }
    static juce::String graphPreparationAdvice(const juce::var& status)
    {
        const auto detail = status["graphInitializationError"];
        const auto reason = detail.isString() ? detail.toString().trim() : juce::String();
        auto u = [](const char* s) { return juce::String::fromUTF8(s); };
        if (reason == "Session requires unsupported processing semantics.")
            return u("当前版本无法使用这个会话所需的处理功能。请选择兼容会话，或用支持这些功能的版本打开。");
        if (reason == "Full-chain oversampling exceeds the supported internal sample rate (384 kHz).")
            return u("处理采样率超过 384 kHz。请降低全链过采样倍率后重试。");
        if (reason.startsWith("Plugin preparation failed: "))
            return u("插件未能准备。请核对插件能否在所选过采样倍率下运行。");
        return {};
    }
    static bool deviceInUse(const juce::var& status)
    {
        const auto error = status["error"];
        const auto reason = status["reason"].toString();
        return (error.isInt() || error.isInt64())
            && static_cast<juce::int64>(error) == juce::int64(int32_t(0x8889000au))
            && (reason == "render-fault" || reason == "capture-fault"
                || reason == "audio-stream-ended" || reason == "endpoint-preflight");
    }
    static juce::String preflightUnavailableEndpoint(const juce::var& status)
    {
        if (status["reason"] != juce::var("endpoint-preflight") || status["outputBackend"] != juce::var("wasapi")) return {};
        const auto error = status["error"];
        if (!error.isInt() && !error.isInt64()) return {};
        const auto code = juce::int64(error);
        if (code != int32_t(0x80070490u) && code != int32_t(0x88890004u)) return {};
        const auto side = status["preflightUnavailableEndpoint"];
        return side == juce::var("input") || side == juce::var("output") ? side.toString() : juce::String();
    }
    static bool captureBufferTransferFailed(const juce::var& status)
    {
        const auto reason = status["reason"].toString();
        const auto stage = status["captureFaultStage"].toString();
        const auto failed = [](const juce::var& value)
        {
            return (value.isInt() || value.isInt64())
                && static_cast<juce::int64>(value) == juce::int64(int32_t(0x80004005u));
        };
        // A capture fault can reach the render thread's existing drain path.
        // Keep the original reason/code; explain only the matching capture
        // record, without claiming that it was the first underlying cause.
        return (reason == "capture-fault" || reason == "render-fault")
            && (stage == "packet-fifo-push" || stage == "gap-fifo-push")
            && failed(status["error"]) && failed(status["captureError"])
            && failed(status["captureFaultError"]);
    }
    static bool crossRateExclusiveBufferTransferFailed(const juce::var& status)
    {
        const auto input = status["inputRate"], output = status["outputClientRate"];
        return captureBufferTransferFailed(status) && status["captureFaultStage"] == juce::var("packet-fifo-push")
            && status["outputBackend"] == juce::var("wasapi") && status["outputMode"] == juce::var("exclusive")
            && input.isInt() && output.isInt() && int(input) > 0 && int(output) > 0 && int(input) != int(output);
    }
    static int exclusiveQueueRate(const juce::var& status)
    {
        const auto input = int(status["inputRate"]);
        const auto output = int(status["outputClientRate"]);
        const auto queueRate = int(status["clockInputRate"]);
        if (status["outputBackend"] != juce::var("wasapi") || status["outputMode"] != juce::var("exclusive")
            || input <= 0 || output <= 0) return 0;
        if (status["clockFrameUnit"] == juce::var("raw-input") && status["fixedSrcActive"] == juce::var(false))
            return queueRate == input ? queueRate : 0;
        if (status["clockFrameUnit"] == juce::var("converted-input") && status["fixedSrcActive"] == juce::var(true))
            return queueRate == output ? queueRate : 0;
        return 0;
    }
    static bool exclusiveInputBacklog(const juce::var& status)
    {
        const auto queueRate = exclusiveQueueRate(status);
        const auto capacity = int(status["clockInputCapacityFrames"]);
        const auto target = int(status["clockInputTargetFrames"]);
        const auto buffered = double(status["clockBufferedInputFrames"]);
        return queueRate > 0 && target > 0 && target < capacity
            && buffered <= capacity && buffered >= 0.75 * capacity && buffered - target >= 0.2 * queueRate;
    }
    struct ExclusiveBacklogTrend
    {
        bool sustained = false;

        void observe(const juce::var& status)
        {
            const int input = status["inputRate"];
            const int output = status["outputClientRate"];
            const int queueRate = exclusiveQueueRate(status);
            const int target = status["clockInputTargetFrames"], capacity = status["clockInputCapacityFrames"];
            const auto buffered = status["clockBufferedInputFrames"];
            const double fill = buffered;
            const auto uptime = static_cast<juce::int64>(status["uptimeMs"]);
            if (!queueRate || !(buffered.isDouble() || buffered.isInt() || buffered.isInt64())
                || !status["renderEverStarted"].isBool() || !bool(status["renderEverStarted"])
                || bool(status["clockRecoveryActive"]) || uptime <= 0 || target <= 0 || target >= capacity
                || !(fill >= 0.0 && fill <= capacity))
            {
                *this = {};
                return;
            }
            const auto elapsed = uptime - sampledAt;
            if (sampledAt == 0 || input != sampledRate || output != sampledOutputRate || queueRate != sampledQueueRate
                || target != sampledTarget || capacity != sampledCapacity
                || elapsed < 0 || elapsed > 1750)
            {
                increasingWindows = 0;
                sampledRate = input;
                sampledOutputRate = output;
                sampledQueueRate = queueRate;
                sampledTarget = target;
                sampledCapacity = capacity;
            }
            else
            {
                if (elapsed < 1000) return; // Includes repeated reads of the same status publication.
                // Demand 20 ms/s of growth in two windows to reject ordinary packet and period jitter.
                increasingWindows = fill - sampledFill >= queueRate * (0.00002 * double(elapsed))
                    ? juce::jmin(2, increasingWindows + 1) : 0;
            }
            sustained = increasingWindows == 2 && fill - target >= 0.05 * queueRate;
            sampledFill = fill;
            sampledAt = uptime;
        }

    private:
        double sampledFill = 0.0;
        juce::int64 sampledAt = 0;
        int sampledRate = 0, sampledOutputRate = 0, sampledQueueRate = 0;
        int sampledTarget = 0, sampledCapacity = 0, increasingWindows = 0;
    };
    static bool missingPluginAtStartup(const juce::var& status)
    {
        return status["reason"] == juce::var("worker-fault")
            && status["renderEverStarted"].equalsWithSameType(juce::var(false))
            && status["workerInitializationErrorAvailable"].equalsWithSameType(juce::var(true))
            && status["workerInitializationError"].isString()
            && status["workerInitializationError"].toString().startsWith("Missing plugin: ");
    }
    static bool captureGapBeyondConcealment(const juce::var& status)
    {
        return status["reason"] == juce::var("capture-fault")
            && status["captureFaultStage"] == juce::var("continuity-rejected")
            && status["captureContinuityReject"] == juce::var("gap-too-large");
    }
    static bool capturePositionUnreliable(const juce::var& status)
    {
        if (status["reason"] != juce::var("capture-fault")
            || status["captureFaultStage"] != juce::var("continuity-rejected")) return false;
        const auto reason = status["captureContinuityReject"].toString();
        return reason == "timestamp-error" || reason == "backward-position" || reason == "unmarked-gap";
    }
    static juce::int64 programmeInsertedFrames(const juce::var& status)
    {
        const auto count = [&](const char* key)
        {
            const auto value = status[key];
            return value.isInt() || value.isInt64() ? juce::jmax(juce::int64(0), juce::int64(value)) : juce::int64(0);
        };
        return juce::jmax(juce::int64(0), count("clockInsertedOutputFrames") - count("clockIdleInsertedOutputFrames"));
    }
    static bool clockRecoveryBudgetExhausted(const juce::var& status)
    {
        const auto error = status["error"], clock = status["clockStatus"];
        const auto used = status["clockInsertedOutputFrames"], budget = status["clockRecoveryBudgetOutputFrames"];
        if (status["reason"].toString() != "render-fault" || !(error.isInt() || error.isInt64())
            || static_cast<juce::int64>(error) != juce::int64(int32_t(0x80004005u))
            || !clock.isInt() || int(clock) != 3 || !(used.isInt() || used.isInt64())
            || !(budget.isInt() || budget.isInt64())) return false;
        // A partial last quantum cannot be used for recovery.
        const auto frames = programmeInsertedFrames(status), limit = static_cast<juce::int64>(budget);
        return frames > 0 && frames <= limit && limit - frames < 256;
    }
    static int outputWriteFrames(const juce::var& status);
    static bool outputReserveTooSmall(const juce::var& status)
    {
        const auto error = status["error"], reserve = status["workerReserveFrames"];
        return status["reason"] == juce::var("render-fault") && status["outputBackend"] == juce::var("wasapi")
            && (error.isInt() || error.isInt64()) && juce::int64(error) == int32_t(0x88890016u)
            && status["renderEverStarted"].isBool() && !bool(status["renderEverStarted"])
            && reserve.isInt() && int(reserve) > 0 && outputWriteFrames(status) > int(reserve);
    }
    static AudioRecovery describe(const juce::var& status)
    {
        const auto value = status["error"];
        if (!value.isInt() && !value.isInt64()) return {};
        const auto wide = static_cast<juce::int64>(value);
        if (wide < INT32_MIN || wide > INT32_MAX || wide >= 0) return {};
        const auto code = static_cast<uint32_t>(wide);
        const auto reason = status["reason"].toString();
        auto u = [](const char* s) { return juce::String::fromUTF8(s); };
        if (reason == "input-only-output" && code == 0x80070057u)
            return {u("所选 YourRack 虚拟设备只用于输入"),
                u("在输出端选择实际听音的耳机、扬声器或 DAC，再启动处理。")};
        if (reason == "cable-feedback-output" && code == 0x80070057u)
            return {u("输出接回了同一条 VB-CABLE"),
                u("在输出端选择实际听音的耳机、扬声器或 DAC，再启动处理。为避免声音循环回送，本次没有打开音频流。")};
        if (reason == "high-quality-output-rate" && code == 0x88890008u)
            return {u("所选输出采样率不支持精密 SRC"),
                u("停止后可关闭精密 SRC 或选择设备提供的 44.1 kHz。独占输入与输出还支持 96 / 192 → 48 kHz、176.4 → 88.2 kHz 和 192 → 96 kHz。此配置尚未启动 DSP 或音频。YourRack 不会自动更改设置。")};
        if (reason == "worker-forced-stop" && code == 0x800705b4u)
            return {u("停止收尾超时"),
                u("停止时 DSP 进程未能正常退出；设备恢复状态见输入区。等待收尾完成后再启动。详细停止记录见「测量」。")};
        // A validated stopped reprepare snapshot can arrive under the
        // render-side propagation of ERROR_PROCESS_ABORTED. Only that
        // terminal evidence may supersede the generic render explanation.
        const bool verifiedReprepare = reason == "render-fault" && code == 0x8007042bu
            && status["phase"] == juce::var("faulted")
            && status["sessionSnapshotReprepare"].equalsWithSameType(juce::var(true));
        if ((reason.startsWith("worker") || verifiedReprepare)
            && status["workerInitializationErrorAvailable"].equalsWithSameType(juce::var(true))
            && status["workerInitializationError"].isString()
            && status["workerInitializationError"].toString() == "Plugin latency or configuration changed; stopped preparation is required.")
            return {u("插件延迟或处理配置已改变"),
                u("等待 DSP 收尾完成。停止后核对插件的质量、前瞻或过采样设置，并保存声音组合；再启动会重新准备插件和并联延迟对齐。运行时未保存的调整需重新确认。")};
        if (reason.startsWith("worker"))
        {
            if (missingPluginAtStartup(status))
                return {u("机架有离线机器"), u("本次尚未播放。打开机架重新关联原插件，或确认暂时停用该机器。原机架设置保留。")};
            return {u("DSP 进程未能完成处理"), u("查看 DSP 原始错误。检查会话中的插件是否可用；可先用简单会话排除插件问题，收尾完成后再启动。")};
        }
        const bool audio = reason == "capture-fault" || reason == "render-fault"
            || reason == "audio-stream-ended" || reason == "endpoint-preflight";
        if (const auto side = sessionFormatChange(status); side != SessionFormatChange::none)
            return {u(side == SessionFormatChange::input ? "入口共享格式已改变" : "输出共享格式已改变"),
                u("Windows 已结束旧音频流。打开接线重新查询原设备，再确认开始监听。")};
        if (const auto side = preflightUnavailableEndpoint(status); side.isNotEmpty())
            return {u(side == "input" ? "所选入口设备不可用" : "所选听音设备不可用"),
                u("本次未开始播放。请打开系统接线，接回设备或重新选择，再准备接线。")};
        if (crossRateExclusiveBufferTransferFailed(status))
            return {u("入口缓冲区无法继续传输"),
                u("本次输入与独占输出使用不同采样率。设备提供更大的输出周期时，可试用更大周期。否则可核对设备是否支持与输入相同的采样率。原设置和故障记录均保留。")};
        if (captureBufferTransferFailed(status))
            return {u("入口缓冲区无法继续传输"),
                u("捕获数据未能进入转换缓冲区，处理已停止。当前记录不能确定底层原因，也不能据此认定 DAC 损坏或插件计算过慢。等待收尾完成后检查系统接线与格式，再手动准备和启动；原设置和原始错误保留，不会自动重试。")};
        if (reason == "render-fault" && status["outputBackend"] == juce::var("asio"))
        {
            if (code == 0x8007051au && status["asioRecoveryGuardRequested"].isBool() && bool(status["asioRecoveryGuardRequested"]))
                return {u("ASIO 配置已变化，自动恢复已停止"), u("驱动当前采样率、buffer 或原生格式与中断前不同。YourRack 未主动设置采样率，也不会重试；收尾后在设置中明确查询驱动，核对通道和格式，再手动启动。")};
            if (code == 0x8007051au)
                return {u("ASIO 当前采样率未通过核对"), u("启动前未能确认驱动仍使用所选采样率，本次保持停止。等待收尾后，检查驱动时钟和采样率，再明确查询驱动并手动启动；不会自动重试或再次设置采样率。")};
            if (code == 0x80004004u)
                return {u("ASIO 驱动请求重新准备"), u("驱动通知了重置、时钟或缓冲变化；当前声路已停止。若本次开启手动接线自动恢复，完整保存与收尾后只核对并重开一次；参数变化则保持停止。也可收尾后明确查询驱动，再手动启动。")};
        }
        if (reason == "audio-start-timeout")
            return {u("入口或 DAC 未能及时准备"), u("核对播放器所选虚拟入口、入口共享格式及 DAC 占用。收尾完成后刷新设备并手动启动；详细读数见信号与延迟。")};
        if (!audio) return {u("本次处理未能完成"), u("查看原始原因和错误码。等待进程收尾完成后检查会话及设备配置，再手动启动。")};
        if (code == 0x80004004u)
            return {u("音频连接已中止"), u("等待收尾完成，确认当前 Windows 会话与设备可用后重新连接。注销、远程会话断开或取消准备都可能出现此状态。")};
        if (reason == "endpoint-preflight" && bool(status["highQualitySrc"]) && code == 0x88890016u)
            return {u("精密 SRC 的入口预填充不足"),
                u("停止后增加入口预填充，或减小输出 buffer。精密转换的固定支撑和采集余量都计入该预算；也可关闭精密 SRC。当前配置保留，尚未启动 DSP 或音频。")};
        if (outputReserveTooSmall(status))
            return {u("输出需要更多处理余量"), u("单次输出最多需要 ") + juce::String(outputWriteFrames(status))
                + u(" 帧，当前处理余量为 ") + status["workerReserveFrames"].toString()
                + u(" 帧。收尾后在「设置 → 设备与缓冲 → 缓冲细项」提高处理余量，再准备接线并手动开机。")};
        if (reason == "render-fault" && code == 0x80004005u)
        {
            auto count = [&](const char* key) -> juce::int64
            {
                const auto v = status[key];
                return v.isInt() || v.isInt64() ? juce::jmax(juce::int64(0), static_cast<juce::int64>(v)) : 0;
            };
            const auto clock = status["clockStatus"];
            const auto used = count("clockInsertedOutputFrames");
            if (clockRecoveryBudgetExhausted(status))
            {
                auto detail = u("输入音频没能及时送达，缓冲不足以维持播放。请在「系统接线」核对输入设备，重新准备后再试听。具体原因尚未确定，可在「测量」查看记录。");
                if (status["captureFaultStage"].toString() == "continuity-rejected"
                    && status["captureContinuityReject"].toString() == "gap-too-large")
                    detail += u(" 捕获端同时报告超过缺口处理范围的中断；两项故障的先后原因仍需原始记录确认。");
                return {u("输入音频未及时送达，处理已停止"), detail};
            }
            // A terminal backend snapshot can still report a running clock.
            // Recovery counters prove that replacement audio was used, but do
            // not prove the first cause or that the clock itself faulted.
            if (clock.isInt() && int(clock) == 2 && count("clockRecoveryEpisodes") > 0 && used > 0)
                return {u("输入供给不足期间停止"),
                    u("本次输入曾未及时提供完整音频块，YourRack 使用过替代音频后停止。记录不能确定是入口、系统调度还是处理管线导致停止，也不能据此认定 DAC 损坏。原设置保留；等待收尾完成后可重新连接，缺失声音无法还原。详细计数与原始错误见「信号与延迟」。")};
            if (count("deadlineMisses") > 0)
                return {u("处理管线未及时交付音频"),
                    u("本次记录到未按时交付可用音频，YourRack 已停止。等待收尾完成后，可尝试在「听音配置」中选择「较大余量」，或降低插件质量、过采样设置，再手动启动。该记录不能区分缺失或无效音频块，也不能确定是插件负载还是系统调度等原因；原始读数保留在「信号与延迟」。"), true};
        }
        if (reason == "capture-fault")
        {
            const auto stage = status["captureFaultStage"].toString();
            if (captureGapBeyondConcealment(status))
                return {u("入口音频中断超过短缺口处理范围"), u("入口时间线出现较长缺失；不是已证明的DSP计算过慢。查看信号与延迟的原始状态，收尾后可重新连接原链路，缺失声音无法还原。")};
            if (stage == "recovery-budget")
                return {u("入口缺失与已有积压超出恢复范围"), u("入口报告音频位置缺失；补齐它与当前已排队的数据会超过恢复范围，YourRack 已停止以免继续积累延迟。缺失声音无法还原。等待收尾后检查设备连接及同机负载，再重新连接；仅增大 buffer 不保证解决，也不能据此认定插件处理过慢。")};
            if (capturePositionUnreliable(status))
            {
                const auto reject = status["captureContinuityReject"].toString();
                const auto title = reject == "timestamp-error" ? u("入口时间戳不可靠")
                    : reject == "backward-position" ? u("入口音频位置倒退") : u("入口音频位置意外跳变");
                return {title, u("入口时间线无法确认，处理已停止。可重新连接，原始记录可在「信号与延迟」查看。")};
            }
            if (stage == "continuity-rejected")
                return {u("入口音频时间位置无法确认"), u("捕获时间戳或包位置未通过连续性检查。YourRack 已停止处理，未推测音频位置；收尾后重新连接，原始拒绝原因保留。")};
            if (stage == "gap-fifo-push" || stage == "packet-fifo-push")
                return {u("入口缓冲区无法继续传输"), u("捕获数据未能进入转换缓冲区。检查同机负载及原始时钟状态；收尾后重新连接，不把缓冲区故障等同于插件计算过慢。")};
        }
        // Values verified against Windows SDK audioclient.h and Initialize docs.
        switch (code)
        {
            case 0x88890028u: return {u("Windows 共享音频周期已锁定"), u("停止使用该输出设备的其他音频程序，等待 YourRack 收尾后刷新设备，核对 buffer 再手动启动。YourRack 不会自动换周期或切到独占。")};
            case 0x88890029u: return {u("Windows 共享音频格式已锁定"), u("停止使用该输出设备的其他音频程序，等待 YourRack 收尾后刷新设备，核对采样率再手动启动。YourRack 不会自动换格式或切到独占。")};
            case 0x88890027u: return {u("设备未接受共享 RAW 模式"), u("等待收尾完成后，明确选择普通共享或独占输出，再查询格式和 buffer。YourRack 不会自动改变输出模式。")};
            case 0x8889000au: return {u("音频设备正被占用"), u("完全退出使用该设备的播放器或转发软件，留意托盘；关闭窗口可能仍在运行。点右上角「教程」或按 F1 查看所选设备的会话，活动程序只是排查线索，不等于独占占用者。收尾后再启动；共享模式也会被独占流阻挡。")};
            case 0x8889000eu: return {u("Windows 已禁用该设备的独占模式"), u("在 Windows 声音面板 → DAC 属性 → 高级，检查允许应用独占控制；或在 YourRack 中明确选择共享输出。")};
            case 0x88890008u: return {u("所选音频格式不受支持"), u("刷新设备后重新选择可用采样率与 buffer；入口共享格式需在 Windows 中单独设置。")};
            case 0x88890004u:
            case 0x88890026u:
                return {u("音频连接已中断"), u("打开接线刷新原设备。设备在线时，先关闭可能独占它的播放器，再开始监听。设备离线时，接回原设备或重新选择。")};
            case 0x88890010u: return {u("Windows 音频服务未运行"), u("先确认 Windows 自身可以正常播放；恢复系统音频后刷新设备并重新启动 YourRack。")};
            case 0x88890019u:
            case 0x88890020u:
            case 0x88890016u: return {u("设备未接受所选 buffer 周期"), u("刷新设备并改选其他可用 buffer，必要时更换采样率。设备查询通过不保证启动时接受相同请求。")};
            default: return {u(reason == "capture-fault" ? "音频入口发生错误" : reason == "render-fault" ? "DAC 输出发生错误" : "音频设备连接失败"),
                u("查看原始错误码；收尾完成后核对设备连接、占用及格式，刷新设备并重新选择入口与 DAC，再手动启动。")};
        }
    }
};
}
