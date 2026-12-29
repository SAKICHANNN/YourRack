#pragma once
#include "transport/EndpointCatalog.h"
#include "transport/PcmCodec.h"
#include <juce_core/juce_core.h>

namespace aura
{
// Explain retained format metadata only; never infer a channel fault from a
// generic query failure or change the capture decoder/device configuration.
struct InputFormatGuidance
{
    static juce::String conversionSummary(const InputOptions& input)
    {
        if (const auto* layout = conversionLayout(input))
            return juce::String(layout->name) + juce::String::fromUTF8(" → 2.0");
        return {};
    }
    static juce::String conversionSuffix(const InputOptions& input)
    {
        if (const auto* layout = conversionLayout(input))
            return juce::String::fromUTF8(" → 2.0")
                + juce::String::fromUTF8((input.channelMask & 0x08) ? " · LFE 舍弃" : "")
                + juce::String::fromUTF8(" · 固定余量 ") + juce::String(layout->headroomDb, 2) + " dB";
        return {};
    }
    static juce::String conversionDetail(const InputOptions& input)
    {
        if (const auto* layout = conversionLayout(input))
            return juce::String(layout->name) + conversionSuffix(input)
                + juce::String::fromUTF8(layout->summedSpeakers ? " · 中置及同侧环绕按 −3 dB 合入" : "");
        return {};
    }
    static bool needsStereo(const InputOptions& input) noexcept
    {
        return !input.supported && uint32_t(input.error) == 0x88890008u
            && input.channels > 0 && input.channels != 2;
    }
    static juce::String summary(const InputOptions& input)
    {
        return juce::String::fromUTF8("入口当前 ") + juce::String(input.channels)
            + juce::String::fromUTF8(" 声道 · 需要 2 声道立体声");
    }
    static juce::String action(EndpointFlow flow)
    {
        return juce::String::fromUTF8("带有受支持扬声器布局的共享入口，可在设置 → 输入接收中启用立体声转换。")
            + juce::String::fromUTF8(flow == EndpointFlow::capture
            ? "教程 → Windows 声音面板 → 录音，调整所选接收端为 2 声道后刷新；设备未提供立体声时改选双声道虚拟入口。"
            : "教程 → Windows 声音面板 → 播放，调整所选入口为 2 声道后刷新；设备未提供立体声时改选双声道虚拟入口。");
    }
private:
    static const PcmCodec::DownmixLayout* conversionLayout(const InputOptions& input) noexcept
    {
        return input.supported && !input.error && input.stereoDownmix
            ? PcmCodec::downmixLayout(input.channels, input.channelMask) : nullptr;
    }
};
}
