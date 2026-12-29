#pragma once
#include <juce_gui_basics/juce_gui_basics.h>

namespace aura::hifi
{
inline constexpr juce::Point<float> textHaloOffsets[]{{-.8f, 0}, {.8f, 0}, {0, -.8f}, {0, .8f},
    {-.6f, -.6f}, {.6f, -.6f}, {-.6f, .6f}, {.6f, .6f}};
// A narrow optical halo, with the original glyph painted last at full contrast.
// Dark printed legends on light metal never emit light.
template <typename Paint>
inline void textWithHalo(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> box,
                         juce::Colour colour, Paint paint)
{
    const bool hasHalo = colour.getBrightness() > .50f;
    // Include the translated draw areas: every halo offset is less than one
    // logical pixel. Preserve the caller's final colour on a clipped pass.
    if (value.isEmpty() || !g.clipRegionIntersects(hasHalo ? box.expanded(1) : box))
    {
        g.setColour(colour);
        return;
    }
    if (hasHalo)
        for (const auto offset : textHaloOffsets)
        {
            juce::Graphics::ScopedSaveState saved(g);
            g.addTransform(juce::AffineTransform::translation(offset.x, offset.y));
            g.setColour(colour.withMultipliedAlpha(.060f)); paint();
        }
    g.setColour(colour); paint();
}
inline void glowText(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> box,
                     juce::Font font, juce::Colour colour, juce::Justification alignment)
{
    g.setFont(font);
    textWithHalo(g, value, box, colour, [&] { g.drawText(value, box, alignment, true); });
}
inline void glowFittedText(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> box,
                           juce::Colour colour, juce::Justification alignment, int lines, float scale = 0.0f)
{
    textWithHalo(g, value, box, colour, [&] { g.drawFittedText(value, box, alignment, lines, scale); });
}
}
