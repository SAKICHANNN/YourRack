#pragma once
#include "audio/FactoryPresets.h"
#include "HifiLookAndFeel.h"

namespace aura
{
struct PresetChoice { const char* id; const char* title; const char* subtitle; int group; };
inline std::span<const PresetChoice> presetChoices()
{
    static constexpr PresetChoice choices[]{
        {"first-listen", "首次接通", "降低 12 dB · 先核对声音路线", 0},
        {"empty-rack", "空机架", "INPUT → OUTPUT · 无效果器", 0},
        {"headphone-listening", "耳机听音", "五段 EQ → 可调串音 → MASTER 限幅", 0},
        {"headphone-speakers", "耳机虚拟音箱", "KEMAR 实测耳部响应 · 前方左右 30° 音箱", 2},
        {"speaker-listening", "扬声器听音", "左右对齐 → 五段 EQ → MASTER 限幅", 0},
        {"headphone-light", "耳机精简听音", "五段 EQ → 可调串音 · 不含限幅器", 4},
        {"speaker-light", "扬声器精简听音", "左右对齐 → 五段 EQ · 不含限幅器", 4},
        {"neutral", "中性增益", "Trim 0 dB · 不添加染色", 1},
        {"precision-eq", "五段 EQ", "最小相位 · 初始平直", 1},
        {"linear-precision-eq", "线性相位五段 EQ", "初始平直 · 会增加处理延迟", 1},
        {"soft-colour", "轻度染色", "4× 染色 · 20% 混合 · 输出 −3 dB", 1},
        {"gentle-resonance", "温和共振抑制", "动态削减最多 2 dB · 有处理延迟", 1},
        {"gentle-resonance-short", "短窗温和抑制", "动态削减最多 2 dB · 窗口较短、频率分辨较粗", 1},
        {"adjustable-crossfeed", "可调耳机串音", "少量左右互馈 · 可调混合、频率与时差", 2},
        {"gentle-crossfeed", "合成耳机串音", "合成 IR 左右互馈 · 非个性化 HRTF", 2},
        {"nearfield-room", "早期反射", "合成房间 IR · 添加弱早期反射", 3},
        {"parallel-space", "原声＋空间", "两路并联混合 → MASTER 限幅", 3},
        {"colour-space", "染色空间链", "染色 → 频谱抑制 → 房间 · 延迟较高", 3}
    };
    return choices;
}
class PresetChoiceRow final : public juce::PopupMenu::CustomComponent, public juce::SettableTooltipClient
{
public:
    PresetChoiceRow(const PresetChoice& choice, const FactoryPreset& preset)
        : CustomComponent(true), title(juce::String::fromUTF8(choice.title)), subtitle(juce::String::fromUTF8(choice.subtitle))
    {
        setTitle(title); setDescription(subtitle + "\n" + juce::String::fromUTF8(preset.description));
        setTooltip(getDescription());
    }
    void getIdealSize(int& width, int& height) override { width = 430; height = 58; }
    void paint(juce::Graphics& g) override
    {
        const auto bounds = getLocalBounds().reduced(4, 2); hifi::inset(g, bounds);
        if (isItemHighlighted())
        {
            g.setColour(hifi::accent.withAlpha(.55f)); g.drawRoundedRectangle(bounds.toFloat().reduced(1), 6, 1);
        }
        g.setColour(hifi::accent.withAlpha(.4f)); g.drawVerticalLine(16, 13, 43);
        hifi::label(g, title, {28, 6, getWidth() - 44, 23}, 15);
        hifi::label(g, subtitle, {28, 31, getWidth() - 44, 19}, 11, hifi::muted);
    }
private:
    juce::String title, subtitle;
};
// Item IDs address the original catalog, never display order.
inline void appendFactoryPresetMenu(juce::PopupMenu& result, const juce::String& heading)
{
    result.addSectionHeader(heading);
    const char* headings[]{"", "基准与音色", "耳机声场", "房间与空间", "精简听音"};
    for (int group = 0; group < 5; ++group)
    {
        juce::PopupMenu choices;
        for (const auto& choice : presetChoices())
        {
            if (choice.group != group) continue;
            for (size_t i = 0; i < factoryPresets().size(); ++i)
            {
                const auto& preset = factoryPresets()[i];
                if (juce::String(choice.id) != preset.id) continue;
                juce::PopupMenu::Item item(juce::String::fromUTF8(choice.title));
                item.setID(100 + int(i)).setCustomComponent(new PresetChoiceRow(choice, preset));
                (group == 0 ? result : choices).addItem(std::move(item)); break;
            }
        }
        if (group != 0 && choices.getNumItems() != 0) result.addSubMenu(juce::String::fromUTF8(headings[group]), choices);
    }
}
// Uses production rows without opening a popup or querying/starting audio.
inline bool presetChoicePreview(const juce::File& file, int width)
{
    juce::Image image(juce::Image::ARGB, width, 70 + int(presetChoices().size()) * 60, true);
    {
        juce::Graphics g(image); g.fillAll(hifi::base);
        hifi::label(g, juce::String::fromUTF8("听音预设 / 菜单条目离屏预览"), {20, 12, width - 40, 28}, 17);
        int y = 52;
        for (const auto& choice : presetChoices())
            for (const auto& preset : factoryPresets())
                if (juce::String(choice.id) == preset.id)
                {
                    PresetChoiceRow row(choice, preset); row.setSize(width - 32, 58);
                    g.drawImageAt(row.createComponentSnapshot(row.getLocalBounds()), 16, y); y += 60; break;
                }
    }
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    return stream && juce::PNGImageFormat().writeImageToStream(image, *stream);
}
}
