#pragma once
#include "HifiLookAndFeel.h"

namespace aura::hifi
{
// A single lit nameplate identifies the active strip even when every fader
// is at zero. Keep the screws clear on the outside edges of the plate.
inline void listeningLegend(juce::Graphics& g, juce::Rectangle<int> bounds, const juce::String& text, bool active)
{
    const auto face = bounds.withY(6).withHeight(24).reduced(8, 0);
    if (!g.clipRegionIntersects(face.expanded(1))) return;
    if (active)
    {
        const auto plaque = face.withSizeKeepingCentre(juce::jmin(112, face.getWidth() - 16), face.getHeight());
        lacquerGlass(g, plaque.toFloat(), 4.f);
        screenText(g, text, plaque.reduced(3, 1), 15.f, juce::Colour(0xffffd79b), juce::Justification::centred);
        return;
    }
    g.setFont(juce::Font(juce::FontOptions(16.f, juce::Font::bold)));
    g.setColour(juce::Colours::white.withAlpha(.5f));
    g.drawText(text, face.translated(0, 1), juce::Justification::centred, true);
    g.setColour(juce::Colour(0xff3b3224));
    g.drawText(text, face, juce::Justification::centred, true);
}
}
