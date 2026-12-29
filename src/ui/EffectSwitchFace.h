#pragma once
#include "HifiLookAndFeel.h"

namespace aura::hifi
{
// The slot and its open editor use the same switch direction and legends.
// A locked or unconfirmed editor draws its status in place of this switch.
inline void effectSwitchFace(juce::Graphics& g, juce::Rectangle<int> bounds, bool active, bool draft, float opacity)
{
    hifi::lacquerGlass(g, bounds.toFloat().reduced(1), 2);
    // A short-throw switch on the front panel. The exposed legend
    // is the current state. Its position still reads in greyscale.
    auto track = bounds.reduced(4, 4);
    const int travel = track.getWidth() / 2;
    const auto cap = (active ? track.removeFromRight(travel) : track.removeFromLeft(travel)).toFloat();
    const auto led = (active ? (draft ? hifi::copper : juce::Colour(0xff86e3b3))
                             : juce::Colour(0xffc0c7cb)).withMultipliedAlpha(opacity);
    g.setColour(led.withMultipliedAlpha(active ? .10f : .035f));
    g.fillRoundedRectangle(track.toFloat(), 2.f);
    hifi::screenText(g, juce::String::fromUTF8(active ? "开" : "关"), track, 16.f, led, juce::Justification::centred);
    juce::ColourGradient metal(juce::Colour(0xffe1ded4), cap.getTopLeft(),
                                juce::Colour(0xff444849), cap.getBottomLeft(), false);
    metal.addColour(.12, juce::Colour(0xffa4a7a4));
    metal.addColour(.52, juce::Colour(0xff777d7e));
    metal.addColour(.84, juce::Colour(0xff666b6b));
    metal.multiplyOpacity(opacity);
    g.setColour(juce::Colours::black.withAlpha(.85f)); g.fillRoundedRectangle(cap.expanded(1.f), 3.f);
    g.setGradientFill(metal); g.fillRoundedRectangle(cap, 2.f);
    for (int i = -1; i <= 1; ++i)
    {
        const auto x = cap.getCentreX() + 4.f * float(i);
        g.setColour(juce::Colours::black.withAlpha(.53f * opacity));
        g.drawLine(x - .5f, cap.getY() + 4, x - .5f, cap.getBottom() - 4);
        g.setColour(juce::Colours::white.withAlpha(.36f * opacity));
        g.drawLine(x + .5f, cap.getY() + 4, x + .5f, cap.getBottom() - 4);
    }
}
}
