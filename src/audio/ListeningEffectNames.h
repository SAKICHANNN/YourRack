#pragma once
#include <juce_core/juce_core.h>
#include <utility>

namespace aura
{
// Shared by the effect browser and the worker's cabinet display metadata.
// Built-in IDs and provider/user names remain unchanged.
inline juce::String listeningEffectName(const juce::String& id)
{
    static const std::pair<const char*, const char*> names[] = {
        {"intuitive-tone", "透明音色"},
        {"intuitive-voicing", "直觉调音"},
        {"Trim", "音量"}, {"Warmth", "温暖染色"}, {"High-pass", "低频清理"}, {"parametric-eq", "五段均衡"},
        {"parametric-eq-linear", "五段线性相位均衡"}, {"parametric-eq-linear-short", "短延迟线性相位均衡"}, {"dynamic-eq", "动态均衡"},
        {"spectral-resonance", "共振抑制"}, {"spectral-resonance-short", "短窗共振抑制"}, {"spectral-resonance-bass", "低频共振抑制"}, {"harmonic-color-4x", "谐波染色 4×"}, {"harmonic-color-8x", "谐波染色 8×"},
        {"crossfeed", "耳机空间"}, {"channel-alignment", "声道对齐"}, {"precision-alignment", "精细时差校准"}, {"peak-limiter", "峰值限制"}, {"stereo-compressor", "立体声压缩"}, {"graphic-eq", "曲线 EQ"},
        {"low-q-shelf", "低频音色"}, {"high-q-shelf", "高频音色"}, {"stereo-field", "立体声宽度"}, {"ms-encode", "M/S 编码"}, {"ms-decode", "M/S 解码"}, {"matrix-ir", "空间响应"}, {"loudness-meter", "响度仪表"}, {"spectrum-analyzer", "频谱仪"}, {"band-limit", "带宽滤波"}};
    for (const auto& name : names) if (id == name.first) return juce::String::fromUTF8(name.second);
    return id;
}
}
