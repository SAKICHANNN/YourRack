#pragma once
#include "HifiLookAndFeel.h"

namespace aura::hifi
{
// The slot and its open editor use the same switch direction and legends.
// A locked or unconfirmed editor draws its status in place of this switch.
inline void effectSwitchFace(juce::Graphics& g, juce::Rectangle<int> bounds, bool active, bool draft, float opacity,
                             float position = -1.f)
{
    hifi::lacquerGlass(g, bounds.toFloat().reduced(1), 2);
    // Keep the confirmed state in a fixed window. The sliding contact can
    // reverse mid-throw, without ever covering the legend or changing it.
    auto track = bounds.reduced(4);
    if (track.isEmpty()) return;
    const auto led = (active ? (draft ? hifi::copper : juce::Colour(0xff86e3b3))
                             : juce::Colour(0xffc0c7cb)).withMultipliedAlpha(opacity);
    const int legend = track.getWidth() < 36 ? track.getWidth() : juce::jlimit(18, 24, track.getWidth() * 2 / 5);
    const auto window = track.removeFromLeft(legend);
    hifi::screenText(g, juce::String::fromUTF8(active ? "开" : "关"), window, 16.f, led, juce::Justification::centred);
    if (track.isEmpty()) return;
    track.removeFromLeft(2);
    const auto rail = track.toFloat();
    g.setColour(led.withMultipliedAlpha(active ? .24f : .08f));
    g.fillRoundedRectangle(rail, 2.f);
    const auto phase = position < 0.f ? (active ? 1.f : 0.f) : juce::jlimit(0.f, 1.f, position);
    const auto width = float((track.getWidth() + 1) / 2);
    const auto cap = rail.withWidth(width).translated((rail.getWidth() - width) * phase, 0.f);
    juce::ColourGradient metal(juce::Colour(0xffe1ded4), cap.getTopLeft(),
                                juce::Colour(0xff444849), cap.getBottomLeft(), false);
    metal.addColour(.12, juce::Colour(0xffa4a7a4));
    metal.addColour(.52, juce::Colour(0xff777d7e));
    metal.addColour(.84, juce::Colour(0xff666b6b));
    metal.multiplyOpacity(opacity);
    g.setColour(juce::Colours::black.withAlpha(.85f)); g.fillRoundedRectangle(cap.expanded(1.f), 3.f);
    g.setGradientFill(metal); g.fillRoundedRectangle(cap, 2.f);
    const int ribs = width >= 14.f ? 1 : 0;
    for (int i = -ribs; i <= ribs; ++i)
    {
        const auto x = cap.getCentreX() + 4.f * float(i);
        g.setColour(juce::Colours::black.withAlpha(.53f * opacity));
        g.drawLine(x - .5f, cap.getY() + 4, x - .5f, cap.getBottom() - 4);
        g.setColour(juce::Colours::white.withAlpha(.36f * opacity));
        g.drawLine(x + .5f, cap.getY() + 4, x + .5f, cap.getBottom() - 4);
    }
}
}
