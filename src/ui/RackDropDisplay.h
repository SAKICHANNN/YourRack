#pragma once
#include "StarterEffectSymbol.h"

namespace aura::rackdrop
{
// A displaced grip points in the direction *that row* will move. The
// transaction still owns the real order, hit boxes and insertion gap.
inline int shift(int slot, int from, int to) noexcept
{
    if (slot > from && slot <= to) return -1;
    if (slot < from && slot >= to) return 1;
    return 0;
}

// Follow vertical hand motion directly. Choose the free side once, using
// the original press, so crossing the midpoint never jumps horizontally.
inline juce::Rectangle<int> badge(juce::Rectangle<int> view, float pressX, float pointerY)
{
    auto area = view.reduced(3);
    if (area.getHeight() < 28 || area.getWidth() < 124) return {};
    const int width = juce::jmin(222, area.getWidth());
    const int height = juce::jmin(40, area.getHeight());
    const int x = view.getX() + juce::roundToInt(pressX);
    const int y = view.getY() + juce::roundToInt(pointerY);
    const int left = x > view.getCentreX() ? x - width - 16 : x + 16;
    // On a long strip leave the neighbour's name and power switch visible.
    const bool wide = area.getWidth() >= width + 270;
    return {juce::jlimit(area.getX() + (wide ? 168 : 0), area.getRight() - width - (wide ? 102 : 0), left),
            juce::jlimit(area.getY(), area.getBottom() - height, y - height / 2), width, height};
}

inline void paintShift(juce::Graphics& g, juce::Rectangle<int> grip, int direction)
{
    const auto slot = grip.toFloat().reduced(2.f);
    g.setColour(juce::Colour(0xff201b17));
    g.fillRoundedRectangle(slot, 3.f);
    const auto c = slot.getCentre();
    const float d = float(direction);
    juce::Path arrow;
    arrow.startNewSubPath(c.x, c.y - 5.f * d);
    arrow.lineTo(c.x, c.y + 5.f * d);
    arrow.startNewSubPath(c.x - 4.f, c.y + d);
    arrow.lineTo(c.x, c.y + 5.f * d);
    arrow.lineTo(c.x + 4.f, c.y + d);
    hifi::screenPath(g, arrow, hifi::copper, 1.45f);
}

inline void paintBadge(juce::Graphics& g, juce::Rectangle<int> box, const juce::String& name,
                       MachineSymbol symbol, int from, int to, float lift)
{
    juce::Graphics::ScopedSaveState clip(g);
    if (!g.reduceClipRegion(box)) return;
    // Only the lid and its shadow lift. Neither the cursor nor the drop
    // line is eased: release always agrees with the indicated slot.
    const auto face = box.toFloat().reduced(2.f, 3.f).translated(0.f, 1.f - 2.f * lift);
    g.setColour(juce::Colours::black.withAlpha(.38f + .31f * lift));
    g.fillRoundedRectangle(face.translated(0, 1.f + 2.f * lift).expanded(1.f), 5.f);
    g.setGradientFill(juce::ColourGradient(juce::Colour(0xff393838), 0, face.getY(),
                                         juce::Colour(0xff101214), 0, face.getBottom(), false));
    g.fillRoundedRectangle(face, 4.f);
    g.setColour(hifi::copper.withAlpha(.68f + .32f * lift));
    g.drawRoundedRectangle(face, 4.f, 1.2f);
    auto text = face.toNearestInt().reduced(7, 1);
    const auto number = [](int n) { return juce::String(n + 1).paddedLeft('0', 2); };
    const auto last = text.removeFromRight(31);
    g.setColour(hifi::copper.withAlpha(.14f + .08f * lift));
    g.fillRoundedRectangle(last.toFloat().reduced(0.f, 2.f), 3.f);
    hifi::screenText(g, number(to), last, 14.f, hifi::ink, juce::Justification::centred);
    const auto c = text.removeFromRight(21).getCentre().toFloat();
    juce::Path arrow;
    arrow.startNewSubPath(c.x - 6, c.y); arrow.lineTo(c.x + 5, c.y);
    arrow.startNewSubPath(c.x + 1, c.y - 4); arrow.lineTo(c.x + 5, c.y); arrow.lineTo(c.x + 1, c.y + 4);
    hifi::screenPath(g, arrow, hifi::copper, 1.5f);
    hifi::screenText(g, number(from), text.removeFromLeft(23), 12.f, hifi::muted);
    if (text.getWidth() >= 92)
        paintMachineSymbol(g, text.removeFromLeft(25).withTrimmedRight(4), symbol, true, true);
    hifi::screenText(g, name, text, 14.f, hifi::ink);
}
}
