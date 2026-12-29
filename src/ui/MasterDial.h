#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <utility>
#include "TextGlow.h"

namespace aura::hifi
{
enum class MasterDialLayer { all, scale, moving };
inline void drawMasterDial (juce::Graphics& g, juce::Rectangle<float> bounds, float position,
                            float start, float end, juce::Slider& slider, MasterDialLayer layer = MasterDialLayer::all)
{
    const float side = juce::jmin (bounds.getWidth(), bounds.getHeight());
    const auto area = bounds.withSizeKeepingCentre (side, side);
    const float r = side * 0.5f;
    if (r < 12.0f)
        return;

    const float cx = area.getCentreX(), cy = area.getCentreY();
    const bool on = slider.isEnabled();
    const bool hot = on && slider.isMouseOverOrDragging();
    const float a = start + juce::jlimit (0.0f, 1.0f, position) * (end - start);

    auto tone = [on] (juce::uint32 argb)
    {
        const auto c = juce::Colour (argb);
        return on ? c : c.withMultipliedSaturation (0.0f).withMultipliedAlpha (0.62f);
    };
    auto angleOf = [&] (double db) { return start + (float) slider.valueToProportionOfLength (db) * (end - start); };
    auto pt = [&] (float ang, float rad) { return juce::Point<float> (cx + std::sin (ang) * rad, cy - std::cos (ang) * rad); };
    auto disc = [&] (float rad) { return juce::Rectangle<float> (cx - rad, cy - rad, rad * 2.0f, rad * 2.0f); };
    auto stroke = [&] (juce::Point<float> p0, juce::Point<float> p1, float w, juce::Colour c)
    {
        juce::Path p;
        p.startNewSubPath (p0);
        p.lineTo (p1);
        g.setColour (c);
        g.strokePath (p, juce::PathStrokeType (w, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    };
    if (layer != MasterDialLayer::moving)
    {
        auto arc = [&] (float rad, float a0, float a1, float w, juce::Colour c)
        {
            juce::Path p;
            p.addCentredArc (cx, cy, rad, rad, 0.0f, a0, a1, true);
            g.setColour (c);
            g.strokePath (p, juce::PathStrokeType (w, juce::PathStrokeType::curved, juce::PathStrokeType::butt));
        };

        // Recessed scale channel: dark floor, inner shadow, static lower lip catch-light.
        const float groove = 0.685f * r;
        arc (groove, start, end, 0.085f * r, tone (0xff15171a));
        arc (groove - 0.034f * r, start, end, 0.012f * r, tone (0xff0a0b0d));
        arc (groove + 0.046f * r, start, end, 0.008f * r, tone (0x2effffff));
        // Unity-to-boost span: neutral raised rail, deliberately not a warning colour.
        arc (groove + 0.012f * r, angleOf (0.0), end, 0.022f * r, tone (0xff5d6168));

        // 6 dB graduations; landmarks longer and ivory; 0 dB replaced by a notch.
        for (int db = -60; db <= 18; db += 6)
        {
            const float ta = angleOf ((double) db);
            if (db == 0)
                continue;
            const bool major = db == -60 || db == -36 || db == -12 || db == 18;
            stroke (pt (ta, groove - (major ? 0.036f : 0.02f) * r), pt (ta, groove + (major ? 0.044f : 0.02f) * r),
                    (major ? 0.02f : 0.011f) * r, tone (major ? 0xffd6d0c2 : 0xff7b8088));
        }
        const float za = angleOf (0.0), zOuter = groove + 0.062f * r;
        juce::Path notch;
        notch.addTriangle (pt (za, groove - 0.03f * r), pt (za - 0.075f, zOuter), pt (za + 0.075f, zOuter));
        g.setColour (tone (0xfff2ede1));
        g.fillPath (notch);

        // Engraved dB landmarks on the plate, kept inside bounds.
        const float fh = 0.13f * r;
        g.setFont (juce::FontOptions (fh, juce::Font::bold));
        const auto textArea = area.reduced (2.5f);
        const std::pair<int, const char*> marks[] = { { -60, "-60" }, { -36, "-36" }, { -12, "-12" }, { 0, "0" }, { 18, "+18" } };
        for (const auto& [db, label] : marks)
        {
            const auto c = pt (angleOf ((double) db), 0.86f * r);
            const auto box = juce::Rectangle<float> (0.34f * r, 0.17f * r).withCentre (c).constrainedWithin (textArea);
            g.setColour (tone (db == 0 ? 0xffebe5d7 : 0xffb9b3a6));
            glowText(g, label, box.toNearestInt(), g.getCurrentFont(), tone(db == 0 ? 0xffebe5d7 : 0xffb9b3a6), juce::Justification::centred);
        }
    }
    if (layer == MasterDialLayer::scale)
        return;

    // Knob body: contact shadow, graphite skirt.
    const float body = 0.60f * r, face = 0.50f * r;
    g.setColour (juce::Colour (0x66000000));
    g.fillEllipse (disc (body).translated (0.0f, 0.022f * r));
    g.setGradientFill (juce::ColourGradient (tone (0xff43464c), cx, cy - body, tone (0xff1b1d20), cx, cy + body, false));
    g.fillEllipse (disc (body));

    // Knurl turns with the knob; its lighting stays fixed to a top-left source.
    for (int i = 0; i < 72; ++i)
    {
        const float ka = a + (float) i * juce::MathConstants<float>::twoPi / 72.0f;
        const float lit = juce::jmax (0.0f, -std::cos (ka + juce::MathConstants<float>::pi * 0.25f));
        const float alpha = 0.10f + 0.22f * lit + (hot ? 0.06f : 0.0f);
        stroke (pt (ka, face + 0.03f * r), pt (ka, body - 0.012f * r), 0.011f * r,
                tone (0xffe4e6ea).withMultipliedAlpha (alpha));
    }

    // Satin silver-graphite face with chamfer and turned concentric grain.
    g.setGradientFill (juce::ColourGradient (tone (0xffb7bac0), cx - face, cy - face, tone (0xff686c73), cx + face, cy + face, false));
    g.fillEllipse (disc (face));
    for (int k = 2; k < 8; ++k)
    {
        g.setColour (juce::Colour (k % 2 == 0 ? 0x10ffffff : 0x0c000000));
        g.drawEllipse (disc (face * (float) k / 8.0f), 0.7f);
    }
    g.setGradientFill (juce::ColourGradient (tone (0xff2a2c30), cx, cy - face, tone (0xffd9dce0), cx, cy + face, false));
    g.drawEllipse (disc (face - 0.012f * r), 0.026f * r);
    g.setColour (tone (0x55000000));
    g.fillEllipse (disc (0.055f * r));

    // Pointer: milled slot with copper inlay (copper only while enabled).
    stroke (pt (a, 0.15f * r), pt (a, face - 0.05f * r), 0.055f * r, tone (0xff1e2024));
    stroke (pt (a, 0.16f * r), pt (a, face - 0.06f * r), 0.026f * r, on ? juce::Colour (0xffc8794a) : tone (0xff8c8f94));

    if (slider.hasKeyboardFocus (false))
    {
        g.setColour (juce::Colour (0xccd8d2c4));
        g.drawEllipse (disc (r - 1.2f), 1.4f);
    }
}
} // namespace aura::hifi
