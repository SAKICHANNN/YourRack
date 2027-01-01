#pragma once
#include "SettingsPlate.h"
#include "StarterEffects.h"
#include <functional>

namespace aura
{
// The same three positions apply to a first insert, an append and a
// connected empty strip. Browsing owns no audio or graph command.
class ListeningBanks final : public juce::Component
{
public:
    static constexpr size_t count = 3;
    static constexpr size_t slots = 6;
    static_assert(starterEffects.size() == slots);

    static const StarterEffect* effect(size_t bank, size_t contact)
    {
        static constexpr const char* pages[count - 1][slots] = {
            {"__curve_minimum__", "parametric-eq", "dynamic-eq", "High-pass",
             "parametric-eq-linear", "parametric-eq-linear-short"},
            {"stereo-field", "channel-alignment", "stereo-compressor", "peak-limiter",
             "loudness-meter", "spectrum-analyzer"}
        };
        jassert(bank < count && contact < slots);
        return bank ? listeningInsert(pages[bank - 1][contact]) : &starterEffects[contact];
    }

    ListeningBanks()
    {
        setComponentID("listening-banks");
        setTitle(juce::String::fromUTF8("效果分类"));
        setInterceptsMouseClicks(false, true);
        const char* labels[] = {"常用", "均衡", "声场 · 动态 · 仪表"};
        for (size_t i = 0; i < tabs.size(); ++i)
        {
            auto& tab = tabs[i];
            tab.setComponentID("listening-bank-" + juce::String(int(i)));
            tab.setButtonText(juce::String::fromUTF8(labels[i]));
            tab.setTitle(tab.getButtonText());
            tab.setTooltip(tab.getTitle());
            tab.setWantsKeyboardFocus(true);
            tab.setExplicitFocusOrder(1 + int(i));
            tab.setMouseCursor(juce::MouseCursor::PointingHandCursor);
            tab.onClick = [this, i] { select(i); };
            addAndMakeVisible(tab);
        }
        reflect();
    }

    // Keep the library reachable even in a narrow parallel branch.
    juce::Rectangle<int> fit(juce::Rectangle<int> row, int spareBelow = 0)
    {
        const int reserve = juce::jlimit(104, 178, row.getWidth() / 3);
        const int width = juce::jmin(390, row.getWidth() - reserve - 6);
        setBounds(row.removeFromLeft(width).withHeight(row.getHeight() + spareBelow));
        row.removeFromLeft(6);
        return row;
    }

    size_t active() const noexcept { return current; }
    juce::TextButton& selectedKey() { return tabs[current]; }
    std::function<void()> onChange, onUp;

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (!hasKeyboardFocus(true) || key.getModifiers().isAnyModifierKeyDown()) return false;
        for (size_t i = 0; i < tabs.size(); ++i)
        {
            if (!tabs[i].hasKeyboardFocus(false)) continue;
            if (key == juce::KeyPress::upKey && onUp) { onUp(); return true; }
            if (key != juce::KeyPress::leftKey && key != juce::KeyPress::rightKey) return false;
            const auto next = (i + (key == juce::KeyPress::rightKey ? 1 : count - 1)) % count;
            tabs[next].grabKeyboardFocus();
            select(next);
            return true;
        }
        return false;
    }

    void resized() override
    {
        auto row = getLocalBounds();
        track = row.removeFromBottom(getHeight() >= 40 ? 9 : 6).reduced(3, 0);
        const int step = row.getWidth() / int(count);
        for (auto& tab : tabs)
            tab.setBounds(row.removeFromLeft(step).withTrimmedRight(3));
        tabs.back().setButtonText(step < 95 ? juce::String::fromUTF8("混音") :
                                   step < 124 ? juce::String::fromUTF8("混音与测量") : tabs.back().getTitle());
    }

    void paint(juce::Graphics& g) override
    {
        if (g.clipRegionIntersects(track))
            hifi::paintSectionTravel(g, track, tabs.front().getWidth(),
                                     hifi::controlPose(*this, false, false, float(current), track));
    }

private:
    void select(size_t next)
    {
        if (next == current || !isShowing() || !isEnabled()) return;
        current = next;
        reflect();
        if (onChange) onChange();
    }

    void reflect()
    {
        for (size_t i = 0; i < tabs.size(); ++i)
            tabs[i].setToggleState(i == current, juce::dontSendNotification);
        repaint(track);
    }

    std::array<juce::TextButton, count> tabs;
    juce::Rectangle<int> track;
    size_t current = 0;
};
}
