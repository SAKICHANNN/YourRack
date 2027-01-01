#pragma once
#include "HifiLookAndFeel.h"

namespace aura
{
// Visual hints only. Never use a display name to resolve a parameter or a
// processor. A renamed slot keeps the device's symbol, unknown devices use
// a patch plug and an unavailable device keeps the existing warning.
enum class MachineSymbol { module, tone, valve, phones, resonance, eq, level, dynamics, limiter, stereo, time, room, analyser, voicing,
                           fiveBand, linear, shortLinear, dynamicEq, highPass, loudness };

inline MachineSymbol machineSymbol(const juce::String& key)
{
    if (key == "intuitive-tone" || key == "Transparent Tone") return MachineSymbol::tone;
    if (key == "intuitive-voicing" || key == "Intuitive Voicing") return MachineSymbol::voicing;
    if (key == "Warmth" || key.startsWith("harmonic-color-") || key.startsWith("Harmonic Color ")) return MachineSymbol::valve;
    if (key == "crossfeed" || key == "Adjustable Crossfeed") return MachineSymbol::phones;
    if (key.startsWith("spectral-resonance") || key.startsWith("Spectral Resonance")) return MachineSymbol::resonance;
    if (key == "parametric-eq" || key == "Parametric EQ") return MachineSymbol::fiveBand;
    if (key == "parametric-eq-linear" || key == "Linear Parametric EQ") return MachineSymbol::linear;
    if (key == "parametric-eq-linear-short" || key == "Short Linear Parametric EQ") return MachineSymbol::shortLinear;
    if (key == "dynamic-eq" || key == "Dynamic EQ") return MachineSymbol::dynamicEq;
    if (key == "High-pass") return MachineSymbol::highPass;
    if (key == "__curve_minimum__" || key.startsWith("parametric-eq") || key == "graphic-eq"
        || key.endsWith("Parametric EQ") || key == "Graphic EQ"
        || key == "band-limit" || key == "Band Limit" || key.endsWith("-q-shelf")
        || key.startsWith("High Q Shelf") || key.startsWith("Low Q Shelf")) return MachineSymbol::eq;
    if (key == "Trim") return MachineSymbol::level;
    if (key == "stereo-compressor" || key == "Stereo Compressor") return MachineSymbol::dynamics;
    if (key == "peak-limiter" || key == "Peak Limiter") return MachineSymbol::limiter;
    if (key == "stereo-field" || key == "Stereo Field" || key == "ms-encode" || key == "ms-decode"
        || key == "Mid/Side Encoder" || key == "Mid/Side Decoder") return MachineSymbol::stereo;
    if (key == "channel-alignment" || key == "precision-alignment" || key == "Precision Alignment"
        || key == "Channel Alignment") return MachineSymbol::time;
    if (key == "matrix-ir" || key == "Matrix IR") return MachineSymbol::room;
    if (key == "loudness-meter" || key == "Loudness Meter") return MachineSymbol::loudness;
    if (key == "spectrum-analyzer" || key == "Spectrum Analyzer") return MachineSymbol::analyser;
    return MachineSymbol::module;
}

inline void paintMachineSymbol(juce::Graphics& g, juce::Rectangle<int> area,
                               MachineSymbol symbol, bool enabled, bool compact)
{
    juce::Graphics::ScopedSaveState save(g);
    if (compact)
        g.addTransform(juce::AffineTransform::scale(.6875f).translated(float(area.getCentreX() - 11), float(area.getCentreY() - 11)));
    else g.setOrigin(area.getCentreX() - 16, area.getCentreY() - 16);
    juce::Path outline, detail;
    auto light = hifi::copper;
    if (symbol == MachineSymbol::tone)
    {
        for (int i = 0; i < 3; ++i)
        {
            const float x = 6.f + i * 10.f;
            const float y = i == 0 ? 19.f : i == 1 ? 8.f : 15.f;
            outline.startNewSubPath(x, 4); outline.lineTo(x, y - 3);
            outline.startNewSubPath(x, y + 3); outline.lineTo(x, 28);
            detail.addRoundedRectangle(x - 3, y - 2, 6, 4, 1);
        }
    }
    else if (symbol == MachineSymbol::voicing)
    {
        // The listener in front of two nested soundstage contours.
        light = juce::Colour(0xff95dfd4);
        outline.startNewSubPath(2, 15);
        outline.cubicTo(3, 1, 29, 1, 30, 15);
        detail.startNewSubPath(7, 17);
        detail.cubicTo(8, 8, 24, 8, 25, 17);
        detail.addEllipse(13, 17, 6, 6);
        outline.startNewSubPath(9, 29);
        outline.quadraticTo(16, 23, 23, 29);
    }
    else if (symbol == MachineSymbol::valve)
    {
        light = juce::Colour(0xffffab65);
        outline.addRoundedRectangle(7, 3, 18, 21, 5);
        outline.startNewSubPath(9, 27); outline.lineTo(23, 27);
        detail.startNewSubPath(11, 18); detail.lineTo(13, 10);
        detail.lineTo(16, 17); detail.lineTo(19, 10); detail.lineTo(21, 18);
    }
    else if (symbol == MachineSymbol::phones)
    {
        light = juce::Colour(0xff96c6ec);
        outline.startNewSubPath(3, 21); outline.lineTo(3, 16);
        outline.cubicTo(3, 0, 29, 0, 29, 16); outline.lineTo(29, 21);
        detail.addRoundedRectangle(5, 16, 5, 11, 2);
        detail.addRoundedRectangle(22, 16, 5, 11, 2);
    }
    else if (symbol == MachineSymbol::resonance)
    {
        light = juce::Colour(0xff8bd5bb);
        for (int x = 4; x <= 28; x += 4)
        {
            const float y = x == 16 ? 3.f : x == 8 || x == 24 ? 14.f : 19.f;
            outline.startNewSubPath(float(x), 27); outline.lineTo(float(x), y);
        }
        detail.startNewSubPath(3, 10); detail.lineTo(10, 10);
        detail.cubicTo(14, 10, 13, 19, 16, 19); detail.cubicTo(19, 19, 18, 10, 22, 10);
        detail.lineTo(29, 10);
    }
    else if (symbol == MachineSymbol::eq)
    {
        light = juce::Colour(0xffbcb5ff);
        outline.startNewSubPath(2, 16); outline.lineTo(30, 16);
        detail.startNewSubPath(2, 21); detail.cubicTo(9, 21, 7, 8, 13, 8);
        detail.cubicTo(19, 8, 19, 23, 24, 23); detail.quadraticTo(27, 23, 30, 16);
        detail.addEllipse(11, 6, 4, 4); detail.addEllipse(22, 21, 4, 4);
    }
    else if (symbol == MachineSymbol::fiveBand)
    {
        light = juce::Colour(0xffbcb5ff);
        constexpr float positions[] = {18, 11, 20, 15, 9};
        for (int i = 0; i < 5; ++i)
        {
            const float x = float(4 + i * 6);
            outline.startNewSubPath(x, 5); outline.lineTo(x, 27);
            detail.startNewSubPath(x - 1.6f, positions[i]); detail.lineTo(x + 1.6f, positions[i]);
        }
    }
    else if (symbol == MachineSymbol::dynamicEq)
    {
        light = juce::Colour(0xff96c6ec);
        outline.startNewSubPath(2, 14); outline.lineTo(30, 14);
        detail.startNewSubPath(2, 14); detail.cubicTo(12, 14, 10, 26, 16, 26);
        detail.cubicTo(22, 26, 20, 14, 30, 14);
        detail.startNewSubPath(16, 3); detail.lineTo(16, 17);
        detail.startNewSubPath(12, 13); detail.lineTo(16, 17); detail.lineTo(20, 13);
    }
    else if (symbol == MachineSymbol::highPass)
    {
        light = juce::Colour(0xff96c6ec);
        outline.startNewSubPath(12, 4); outline.lineTo(12, 28);
        detail.startNewSubPath(3, 27); detail.cubicTo(9, 25, 8, 9, 17, 9);
        detail.lineTo(30, 9); detail.addEllipse(10, 9, 4, 4);
    }
    else if (symbol == MachineSymbol::linear || symbol == MachineSymbol::shortLinear)
    {
        // Symmetric impulse, with a shorter support for the low-latency version.
        light = juce::Colour(0xffcab9ff);
        const bool brief = symbol == MachineSymbol::shortLinear;
        outline.startNewSubPath(2, 18); outline.lineTo(30, 18);
        for (float sign : {-1.f, 1.f})
        {
            const float step = sign * (brief ? 3.f : 4.5f);
            detail.startNewSubPath(16, 4);
            detail.cubicTo(16 + step, 4, 16 + step * .6f, 24, 16 + step * 1.4f, 24);
            detail.cubicTo(16 + step * 2, 24, 16 + step * 2, 14, 16 + step * 2.4f, 14);
            detail.lineTo(16 + step * 3, 18);
        }
        if (brief)
        {
            detail.startNewSubPath(2, 5); detail.lineTo(6, 9); detail.lineTo(2, 13);
            detail.startNewSubPath(30, 5); detail.lineTo(26, 9); detail.lineTo(30, 13);
        }
    }
    else if (symbol == MachineSymbol::level)
    {
        light = juce::Colour(0xffb9d7ea);
        outline.addCentredArc(16, 17, 12, 12, 0, -2.48f, 2.48f, true);
        detail.addEllipse(8, 9, 16, 16);
        detail.startNewSubPath(16, 17); detail.lineTo(20, 12);
    }
    else if (symbol == MachineSymbol::dynamics || symbol == MachineSymbol::limiter)
    {
        light = juce::Colour(0xffeca179);
        outline.startNewSubPath(4, 4); outline.lineTo(4, 28); outline.lineTo(28, 28);
        detail.startNewSubPath(5, 26); detail.lineTo(17, 14);
        detail.lineTo(29, symbol == MachineSymbol::limiter ? 14.f : 9.f);
        detail.addEllipse(15, 12, 4, 4);
    }
    else if (symbol == MachineSymbol::stereo)
    {
        light = juce::Colour(0xff96c6ec);
        outline.addEllipse(2, 6, 18, 20); detail.addEllipse(12, 6, 18, 20);
    }
    else if (symbol == MachineSymbol::time)
    {
        light = juce::Colour(0xff9fd7d0);
        outline.startNewSubPath(2, 12); outline.lineTo(9, 12); outline.lineTo(9, 4);
        outline.lineTo(17, 4); outline.lineTo(17, 12); outline.lineTo(30, 12);
        detail.startNewSubPath(2, 27); detail.lineTo(15, 27); detail.lineTo(15, 19);
        detail.lineTo(23, 19); detail.lineTo(23, 27); detail.lineTo(30, 27);
    }
    else if (symbol == MachineSymbol::room)
    {
        light = juce::Colour(0xff96c6ec);
        outline.addRoundedRectangle(3, 4, 26, 24, 2);
        detail.startNewSubPath(4, 5); detail.lineTo(10, 11); detail.lineTo(22, 11); detail.lineTo(28, 5);
        detail.startNewSubPath(10, 11); detail.lineTo(10, 22); detail.lineTo(4, 27);
        detail.startNewSubPath(22, 11); detail.lineTo(22, 22); detail.lineTo(28, 27);
    }
    else if (symbol == MachineSymbol::loudness)
    {
        light = juce::Colour(0xff8bd5bb);
        outline.addRoundedRectangle(2, 6, 28, 20, 3);
        detail.addCentredArc(16, 22, 10, 10, 0, -1.10f, 1.10f, true);
        detail.startNewSubPath(16, 22); detail.lineTo(21, 10);
    }
    else if (symbol == MachineSymbol::analyser)
    {
        light = juce::Colour(0xff8bd5bb);
        outline.startNewSubPath(3, 28); outline.lineTo(29, 28);
        for (int i = 0; i != 5; ++i)
        {
            const float x = float(4 + i * 6);
            detail.startNewSubPath(x, 24); detail.lineTo(x, float(4 + (i * 11 + 9) % 17));
        }
    }
    else
    {
        light = juce::Colour(0xffc4c9d0);
        outline.addRoundedRectangle(8, 12, 16, 12, 3);
        detail.startNewSubPath(12, 4); detail.lineTo(12, 12);
        detail.startNewSubPath(20, 4); detail.lineTo(20, 12);
        detail.startNewSubPath(16, 24); detail.lineTo(16, 30);
    }
    const float alpha = enabled ? 1.f : .4f;
    hifi::screenPath(g, outline, light.withAlpha(alpha * .58f), 1.5f);
    hifi::screenPath(g, detail, light.withAlpha(alpha), compact ? 2.1f : 1.8f);
}

inline void paintStarterSymbol(juce::Graphics& g, juce::Rectangle<int> area,
                               const juce::String& id, bool enabled)
{
    paintMachineSymbol(g, area, machineSymbol(id), enabled, false);
}

}
