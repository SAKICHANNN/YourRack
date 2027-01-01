#pragma once
#include "HifiLookAndFeel.h"

namespace aura
{
// A short, unambiguous insert chain can show its neighbours in place.
// Leave the actual selector in the lit slot: its full menu, keyboard and
// accessibility behaviour still belong to the original control.
class EffectOrderKeys final : public juce::Component
{
public:
    struct Item
    {
        int id;
        juce::String name, path;
        bool bypassed = false;
    };

    EffectOrderKeys()
    {
        setInterceptsMouseClicks(false, true);
        setComponentID("effect-order-keys");
    }

    // A stopped editor is recreated for the next processor. Only pass the
    // visible light's fractional slot across that boundary, never an item ID.
    float visibleLamp() const noexcept { return current && isShowing() ? lamp : -1.f; }

    void replace(const std::vector<Item>& items, float previous = -1.f)
    {
        lightFrom = previous;
        lamp = -1.f;
        keys.clear();
        current = 0;
        minimum = 122;
        setVisible(false);
        if (items.size() < 2 || items.size() > 4) return;
        for (size_t i = 0; i < items.size(); ++i)
        {
            const auto& item = items[i];
            // Never join a send, a partial chain or ambiguously named channels.
            if (item.id <= 0 || item.path != juce::String::fromUTF8("主输出")
                || !item.name.startsWith(juce::String(int(i + 1)).paddedLeft('0', 2) + "  ")
                || item.name.substring(4).trim().isEmpty()) return;
            const auto font = juce::Font(juce::FontOptions(14.f));
            minimum = juce::jmax(minimum, 46 + juce::GlyphArrangement::getStringWidthInt(font, item.name));
        }
        for (const auto& item : items)
        {
            auto key = std::make_unique<Key>(item);
            key->onClick = [this, id = item.id]
            {
                if (!isShowing() || !isEnabled() || !current || id == current
                    || juce::Component::getCurrentlyModalComponent()) return;
                if (auto choose = onSelect) choose(id);
            };
            addChildComponent(*key);
            keys.push_back(std::move(key));
        }
    }

    // Pixel widths are independent of the current selection. A switch
    // must not slide a different effect underneath the pointer.
    bool fits(int width, int selectedId) const
    {
        return selectedId > 0 && width >= (minimum + gap) * int(keys.size()) - gap
            && std::any_of(keys.begin(), keys.end(), [selectedId](const auto& key) { return key->item.id == selectedId; });
    }

    juce::Rectangle<int> place(juce::Rectangle<int> row, juce::ComboBox& selector, bool useKeys)
    {
        const int selected = useKeys ? selector.getSelectedId() : 0;
        const bool active = fits(row.getWidth(), selected);
        const auto selectedOff = active && std::any_of(keys.begin(), keys.end(), [selected](const auto& key)
            { return key->item.id == selected && key->item.bypassed; });
        const bool changed = selector.getProperties().set("auraEffectKey", active);
        if (selector.getProperties().set("auraEffectKeyOff", selectedOff) || changed) selector.repaint();
        if (!active)
        {
            if (current) { lightFrom = -1.f; lamp = -1.f; }
            current = 0;
            setVisible(false);
            return row;
        }
        if (current != selected || row != getBounds())
        {
            current = selected;
            setBounds(row);
            const auto count = int(keys.size());
            for (int i = 0; i < count; ++i)
            {
                auto& key = *keys[size_t(i)];
                const int left = i * (getWidth() + gap) / count;
                const int right = (i + 1) * (getWidth() + gap) / count - gap;
                const auto cell = getLocalBounds().withX(left).withWidth(right - left);
                const bool picked = key.item.id == selected;
                key.setVisible(!picked);
                key.setBounds(cell);
                if (picked) { contact = cell; detent = i; }
            }
            repaint();
        }
        setVisible(true);
        return contact.reduced(2, 1) + getPosition();
    }

    // A stopped editor can also be bypassed from the neighbouring slot rail.
    // No topology change, no remount and no loss of the selected contact.
    void setBypassed(int id, bool off, juce::ComboBox& selector)
    {
        for (auto& key : keys)
            if (key->item.id == id && key->item.bypassed != off)
            {
                key->setBypassed(off);
                if (current == id && selector.getProperties().set("auraEffectKeyOff", off)) selector.repaint();
                return;
            }
    }

    void paint(juce::Graphics& g) override
    {
        const auto lit = contact.toFloat().reduced(.5f);
        g.setColour(hifi::copper.withAlpha(isEnabled() ? .88f : .38f));
        g.drawRoundedRectangle(lit, 5.f, 1.f);
    }

    void paintOverChildren(juce::Graphics& g) override
    {
        if (keys.size() < 2 || !current) return;
        // The active outline, label, focus and click areas change immediately.
        // Only the thin pilot light moves along the top rail.
        const auto rail = getLocalBounds().withHeight(5);
        if (!g.clipRegionIntersects(rail)) return;
        const auto from = std::exchange(lightFrom, -1.f);
        if (lamp < 0)
            if (auto* theme = dynamic_cast<hifi::LookAndFeel*>(&getLookAndFeel()))
                theme->motion.read(*this, false, false, from >= 0 && from <= float(keys.size() - 1) ? from : float(detent), true, rail);
        lamp = hifi::controlPose(*this, false, false, float(detent), rail).position;
        const auto pitch = float(getWidth() + gap) / float(keys.size());
        const auto x = float(contact.getCentreX()) + (lamp - float(detent)) * pitch;
        const float travel = juce::jmin(1.f, std::abs(lamp - float(detent)));
        const auto beam = juce::Rectangle<float>(22.f + 14.f * travel, 2.1f).withCentre({x, 1.25f});
        g.setColour(hifi::copper.withAlpha(isEnabled() ? .20f : .06f));
        g.fillRoundedRectangle(beam.expanded(3.f, 1.8f), 2.f);
        g.setColour(hifi::copper.withAlpha(isEnabled() ? .98f : .42f));
        g.fillRoundedRectangle(beam, 1.f);
    }

    std::function<void(int)> onSelect;

private:
    struct Key final : juce::TextButton
    {
        explicit Key(const Item& source) : item(source)
        {
            setComponentID("effect-order-" + item.name.substring(0, 2));
            setBypassed(item.bypassed);
            setWantsKeyboardFocus(true);
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }

        void setBypassed(bool off)
        {
            item.bypassed = off;
            const auto caption = item.name + (off ? juce::String::fromUTF8(" · 已关闭") : juce::String());
            setButtonText(caption);
            setTitle(juce::String::fromUTF8("切换到 ") + caption);
            setTooltip(item.path + " / " + caption);
        }

        void paintButton(juce::Graphics& g, bool hover, bool down) override
        {
            const auto touch = hifi::controlPose(*this, hover, down);
            auto face = getLocalBounds().toFloat().reduced(.5f, 1.f).translated(0.f, touch.press);
            const auto ink = isEnabled() ? hifi::ink.interpolatedWith(hifi::accent, touch.light) : hifi::muted.withAlpha(.62f);
            g.setGradientFill(juce::ColourGradient(hifi::ink.withAlpha(.095f + .075f * touch.light - .06f * touch.press),
                0.f, face.getY(), hifi::ink.withAlpha(.025f), 0.f, face.getBottom(), false));
            g.fillRoundedRectangle(face, 4.f);
            g.setColour(hasKeyboardFocus(true) ? hifi::accent : hifi::ink.withAlpha(.21f + .34f * touch.light));
            g.drawRoundedRectangle(face, 4.f, 1.f);
            auto label = getLocalBounds().reduced(8, 2).translated(0, juce::roundToInt(touch.press));
            hifi::screenText(g, item.bypassed ? juce::String::fromUTF8("关") : item.name.substring(0, 2),
                             label.removeFromLeft(20), item.bypassed ? 14.f : 12.f,
                             isEnabled() && !item.bypassed ? hifi::copper : hifi::muted, juce::Justification::centred);
            g.setColour(hifi::ink.withAlpha(.22f));
            g.drawVerticalLine(label.getX()+3, float(label.getY()+5), float(label.getBottom()-5));
            hifi::screenText(g, item.name.substring(4), label.withTrimmedLeft(9), 14.f,
                             item.bypassed ? ink.interpolatedWith(hifi::muted, .72f) : ink, juce::Justification::centredLeft);
        }

        Item item;
    };

    static constexpr int gap = 6;
    std::vector<std::unique_ptr<Key>> keys;
    int current = 0, minimum = 122, detent = 0;
    float lamp = -1.f, lightFrom = -1.f;
    juce::Rectangle<int> contact;
};
}
