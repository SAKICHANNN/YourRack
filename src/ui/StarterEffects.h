#pragma once
#include <array>
#include <juce_core/juce_core.h>

namespace aura
{
// A single native effect in its factory state. Never resolves a third-party
// format or loads the listener's running graph on the message thread.
juce::var firstEffectSlot(const juce::String& id);

// Only used to prefill a local library search. Never a plug-in locator,
// effect ID or playback instruction.
inline bool validEffectFilter(const juce::String& s)
{
    return s.isNotEmpty() && s.length() <= 80 && s == s.trim()
        && !s.containsChar(0) && !s.containsAnyOf("\r\n\t");
}

struct StarterEffect
{
    const char* id;
    const char* title;
    const char* shortPurpose;
    const char* purpose;
    const char* searchAlias = ""; // Also find older task labels without changing the name on insertion.
};

inline constexpr std::array starterEffects{
    StarterEffect{"intuitive-tone", "透明音色", "调整低音、人声和亮度", "用六个推子调节低音、亮度等听感", "调整整体音色"},
    StarterEffect{"intuitive-voicing", "直觉调音", "按听感调纵深、宽度和细节", "搜索 48 个听感词，调节声场、解析和动态"},
    StarterEffect{"Warmth", "温暖染色", "让声音更暖", "加入少量谐波，改变声音的质感", "用少量谐波改变质感"},
    StarterEffect{"crossfeed", "耳机空间", "减轻声音贴着两耳的感觉", "适量混合左右声道，减轻声音贴在两耳的感觉", "让耳机声像更自然"},
    StarterEffect{"spectral-resonance", "共振抑制", "减轻刺耳的共振", "只在突出的频率出现时压低它们", "只压低突出的频率"},
    StarterEffect{"__curve_minimum__", "曲线 EQ", "拖动频点调均衡", "从平直曲线开始，拖动频点调节低音、中音和高音"}
};

// More choices by name, without adding another row of controls to the
// six-key panel. These are native, standalone effects. Assets, imported
// providers and routing operations always use the full catalogue.
inline constexpr std::array namedListeningEffects{
    StarterEffect{"parametric-eq", "五段均衡", "调节五个频段的强弱和带宽", "从平直曲线开始，拖动五个频点或调节旋钮", "五段EQ|参数均衡|参数EQ|PEQ|5bandEQ|fivebandEQ"},
    StarterEffect{"parametric-eq-linear", "五段线性相位均衡", "保持相位关系，会增加延迟", "从平直曲线开始，线性相位会增加延迟并可能产生前振铃", "线性相位EQ|linearphaseEQ|linearEQ"},
    StarterEffect{"parametric-eq-linear-short", "短延迟线性相位均衡", "缩短延迟，降低低频精度", "线性相位的短延迟模式，低频精度较低，仍会增加延迟", "短延迟线性相位EQ|shortlinearEQ"},
    StarterEffect{"dynamic-eq", "动态均衡", "只在信号变强时衰减", "设定频率、阈值和最大衰减，按需压低一个频段", "动态EQ|动态均衡器"},
    StarterEffect{"stereo-field", "立体声宽度", "调整左右声道的展开程度", "收窄或展开左右声道，也可切换到单声道", "立体声声场|stereowidth|单声道|mono"},
    StarterEffect{"stereo-compressor", "立体声压缩", "缩小强弱差距", "压低较响的部分，左右声道联动", "压缩器|压缩机|compressor"},
    StarterEffect{"peak-limiter", "峰值限制", "控制采样峰值", "限制左右声道的采样峰值，减少过高的瞬时电平", "限幅器|限制器|limiter"},
    StarterEffect{"loudness-meter", "响度仪表", "测量响度，保留原声", "查看瞬时、短时和积分响度，保留原声", "响度计|响度表|LUFS"},
    StarterEffect{"spectrum-analyzer", "频谱仪", "查看各频段的强弱", "查看这里的频率分布，保留原声", "频谱分析|频谱分析仪|频谱图|spectrum"},
    StarterEffect{"channel-alignment", "声道对齐", "微调左右声道差异", "分别调整左右声道的电平、极性和延迟", "左右平衡|声道平衡|左右对齐"},
    StarterEffect{"High-pass", "低频清理", "减轻低频隆隆声", "用高通滤波器削弱截止频率以下的低频", "高通|低切|高通滤波|HPF|rumble"}
};

inline juce::String listeningNameKey(const juce::String& name)
{
    return name.removeCharacters(juce::String::fromUTF8(" \t\r\n 　-_‐‑–—−")).toLowerCase();
}

// Shared exact spellings for quick add and the full library. Each alias
// is one token. Never split a user's search or resolve a provider from it.
inline const StarterEffect* namedListeningMatch(const juce::String& key)
{
    if (key.isEmpty() || key.containsChar('|')) return nullptr;
    static const auto names = []
    {
        std::array<juce::String, namedListeningEffects.size()> items;
        for (size_t i = 0; i < items.size(); ++i)
        {
            const auto& entry = namedListeningEffects[i];
            items[i] = listeningNameKey(juce::String("|") + entry.id + "|" + juce::String::fromUTF8(entry.title)
                                      + "|" + juce::String::fromUTF8(entry.searchAlias) + "|");
        }
        return items;
    }();
    const auto token = "|" + key + "|";
    for (size_t i = 0; i < names.size(); ++i)
        if (names[i].contains(token)) return &namedListeningEffects[i];
    return nullptr;
}

inline const StarterEffect* listeningInsert(const juce::String& id)
{
    for (const auto& effect : starterEffects) if (id == effect.id) return &effect;
    for (const auto& effect : namedListeningEffects) if (id == effect.id) return &effect;
    return nullptr;
}
}
