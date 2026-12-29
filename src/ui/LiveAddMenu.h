#pragma once
#include "StarterEffectSymbol.h"
#include "StarterEffects.h"
#include "audio/ListeningEffectNames.h"

namespace aura::liveAdd
{
// The desk can host its own menu. A native plugin editor needs a separate
// popup peer so the plugin's child HWND cannot cover the options.
inline constexpr int library = 100;
class Position final : public juce::PopupMenu::CustomComponent
{
public:
    explicit Position(juce::String text) : CustomComponent(false), route(std::move(text))
    {
        setTitle(route + juce::String::fromUTF8(" · 添加并试听"));
        setInterceptsMouseClicks(false, false);
    }
    void getIdealSize(int& width, int& height) override { width = 352; height = 44; }
    void paint(juce::Graphics& g) override
    {
        auto display = getLocalBounds().reduced(4, 3);
        hifi::lacquerGlass(g, display.toFloat());
        auto inside = display.reduced(12, 0);
        auto right = inside.removeFromRight(90);
        hifi::screenLabel(g, route, inside, 14.f, hifi::ink);
        hifi::screenText(g, juce::String::fromUTF8("添加并试听"), right, 13.f, hifi::copper, juce::Justification::centredRight);
    }
private:
    const juce::String route;
};

class Row final : public juce::PopupMenu::CustomComponent
{
    static juce::String descriptionFor(const StarterEffect* effect)
    {
        if (!effect) return juce::String::fromUTF8("内置效果、插件与导入");
        const auto name = listeningEffectName(effect->id);
        const auto purpose = juce::String::fromUTF8(effect->shortPurpose);
        if (name == effect->id || name == juce::String::fromUTF8(effect->title)) return purpose;
        return name + juce::String::fromUTF8(" · ") + purpose;
    }
public:
    explicit Row(const StarterEffect* effect)
        : CustomComponent(true),
          id(effect ? effect->id : ""),
          title(juce::String::fromUTF8(effect ? effect->title : "搜索与全部效果")),
          hint(descriptionFor(effect))
    {
        setComponentID("live-add-" + (id.isEmpty() ? juce::String("library") : id));
        setTitle(caption()); setDescription(hint);
    }

    juce::String caption() const
    { return id.isEmpty() ? title : title + juce::String::fromUTF8(" · 添加并试听"); }

    void getIdealSize(int& width, int& height) override { width = 352; height = 56; }
    void paint(juce::Graphics& g) override
    {
        const auto seat = getLocalBounds().reduced(4, 2);
        const bool over = isItemHighlighted();
        hifi::inset(g, seat);
        if (over)
        {
            g.setColour(hifi::accent.withAlpha(.08f)); g.fillRoundedRectangle(seat.toFloat().reduced(2), 4);
            g.setColour(hifi::copper.withAlpha(.8f)); g.drawRoundedRectangle(seat.toFloat().reduced(1), 5, 1.3f);
        }
        auto glyph = seat.withWidth(52);
        if (id.isNotEmpty()) paintStarterSymbol(g, glyph, id, isEnabled());
        else
        {
            juce::Path lens;
            const auto c = glyph.getCentre().toFloat();
            lens.addEllipse(c.x - 11, c.y - 11, 16, 16);
            lens.startNewSubPath(c.x + 3, c.y + 3); lens.lineTo(c.x + 11, c.y + 11);
            hifi::screenPath(g, lens, hifi::ink, 1.8f);
        }
        const int badgeWidth = id.isNotEmpty() ? 100 : 35;
        const int right = seat.getRight() - 14;
        hifi::screenLabel(g, title, {glyph.getRight(), 6, right-glyph.getRight()-badgeWidth, 24},
            15.5f, over ? hifi::ink : hifi::accent);
        hifi::screenText(g, hint, {glyph.getRight(), 29, right-glyph.getRight(), 20},
            12.f, over ? hifi::ink : hifi::muted);
        if (id.isEmpty() || over)
        {
            hifi::screenText(g, juce::String::fromUTF8(id.isEmpty() ? "›" : "添加并试听"),
                {right-badgeWidth, 0, badgeWidth, getHeight()}, id.isEmpty() ? 20.f : 13.f, hifi::copper, juce::Justification::centredRight);
            return;
        }
        juce::Path plus;
        const float x = float(right) - 10.f, y = float(getHeight()) * .5f;
        plus.startNewSubPath(x - 6.f, y); plus.lineTo(x + 6.f, y);
        plus.startNewSubPath(x, y - 6.f); plus.lineTo(x, y + 6.f);
        hifi::screenPath(g, plus, hifi::copper.withAlpha(.82f), 1.7f);
    }
private:
    const juce::String id, title, hint;
};

inline juce::PopupMenu menu(int count, const juce::String& after)
{
    juce::PopupMenu items;
    const auto number = [](int n) { return juce::String(n).paddedLeft('0', 2); };
    auto name = after.replaceCharacters("\r\n\t", "   ").trim();
    if (name.length() > 9) name = name.substring(0, 8) + juce::String::fromUTF8("…");
    const auto route = count == 0 ? juce::String::fromUTF8("输入  →  01  →  输出")
        : juce::String::fromUTF8("串联末尾   ") + number(count) + " " + name
            + juce::String::fromUTF8("  →  ") + number(count + 1);
    juce::PopupMenu::Item position(route + juce::String::fromUTF8(" · 添加并试听"));
    position.setID(library + 1).setCustomComponent(new Position(route)).setEnabled(false);
    items.addItem(std::move(position));
    const auto add = [&](const StarterEffect* effect, int key)
    {
        auto* row = new Row(effect);
        juce::PopupMenu::Item item(row->caption());
        item.setID(key).setCustomComponent(row);
        items.addItem(std::move(item));
    };
    for (size_t i = 0; i < starterEffects.size(); ++i) add(&starterEffects[i], int(i)+1);
    items.addSeparator();
    add(nullptr, library);
    return items;
}
}
