#pragma once
#include <array>
#include <juce_core/juce_core.h>

namespace aura
{
// A single native effect in its factory state. Never resolves a third-party
// format or loads the listener's running graph on the message thread.
juce::var firstEffectSlot(const juce::String& id);

struct StarterEffect
{
    const char* id;
    const char* title;
    const char* shortPurpose;
    const char* purpose;
};

inline constexpr std::array starterEffects{
    StarterEffect{"intuitive-tone", "调整整体音色", "低音、人声和亮度", "用六个推子调节低音、亮度等听感"},
    StarterEffect{"intuitive-voicing", "直觉调音", "按听感调纵深、宽度和细节", "搜索 48 个听感词，调节声场、解析和动态"},
    StarterEffect{"Warmth", "让声音更暖", "用少量谐波改变质感", "加入少量谐波，改变声音的质感"},
    StarterEffect{"crossfeed", "让耳机声像更自然", "减轻声音贴着两耳的感觉", "适量混合左右声道，减轻声音贴在两耳的感觉"},
    StarterEffect{"spectral-resonance", "减轻刺耳的共振", "只压低突出的频率", "只在突出的频率出现时压低它们"},
    StarterEffect{"__curve_minimum__", "曲线 EQ", "拖动频点调均衡", "从平直曲线开始，拖动频点调节低音、中音和高音"}
};
}
