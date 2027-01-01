#pragma once
#include "HifiLookAndFeel.h"

namespace aura::hifi
{
// The legend and active key follow the action immediately. The light
// sweeps between stops independently of when the new panel first paints.
inline juce::Colour dualPositionFace(juce::Graphics& g, juce::Rectangle<float> box, bool right,
                                     bool enabled, const ControlMotion::Pose& pose)
{
    const auto light = !enabled ? muted : modern() ? juce::Colour(0xff8adee6)
                     : titanium() ? juce::Colour(0xffabd0ed) : juce::Colour(0xffffbf85);

    // The selected key must read correctly even on the first frame after
    // a slow view change. Only the reflection travels across the bezel.
    const auto frame = box.reduced(2);
    g.setColour(juce::Colour(0xff505250));
    g.fillRoundedRectangle(frame.translated(0, .6f), 6.f);
    g.setColour(juce::Colour(0xff090b0b));
    g.fillRoundedRectangle(frame, 6.f);
    const auto slot = frame.reduced(2.f);
    const auto pitch = slot.getWidth() * .5f;
    const auto stop = slot.withWidth(pitch);
    const auto chosen = stop.translated(right ? pitch : 0.f, 0.f);
    const auto cap = chosen.reduced(.5f).withTrimmedTop(pose.press * 1.5f);
    const auto shine = pose.light * .12f;
    juce::ColourGradient enamel(juce::Colour(0xff454a4c).brighter(shine), 0, cap.getY(),
                                juce::Colour(0xff222628).brighter(shine), 0, cap.getBottom(), false);
    enamel.addColour(.15, juce::Colour(0xff35393b).brighter(shine));
    g.setGradientFill(enamel);
    g.fillRoundedRectangle(cap, 4.f);
    g.setColour(juce::Colours::white.withAlpha(.12f));
    g.drawRoundedRectangle(cap.reduced(.5f), 4.f, 1.f);

    // A tapered sweep follows both sampled edges, so a quick reversal
    // picks up the visible light without restarting at the other end.
    const float rest = right ? 1.f : 0.f;
    if (pose.position != rest || pose.trailing != rest)
    {
        const float a = stop.getCentreX() + pitch * pose.position;
        const float b = stop.getCentreX() + pitch * pose.trailing;
        const float span = std::abs(a - b) + pitch * .38f;
        const auto streak = juce::Rectangle<float>(span, 2.f).withCentre({.5f * (a + b), chosen.getBottom() - 3.5f});
        // No second lamp on the first frame: the reflection is only
        // visible when the advancing and trailing edges separate.
        const float glow = juce::jmin(.59f, 3.f * std::abs(pose.position - pose.trailing));
        g.setColour(light.withMultipliedAlpha(glow * .20f));
        g.fillRoundedRectangle(streak.expanded(1.f, 1.5f), 2.5f);
        g.setColour(light.withMultipliedAlpha(glow));
        g.fillRoundedRectangle(streak, 1.f);
    }
    const auto stripe = chosen.withSizeKeepingCentre(pitch * .38f, 2.f)
                              .withBottomY(chosen.getBottom() - 2.5f);
    g.setColour(light.withAlpha(.13f));
    g.fillRoundedRectangle(stripe.expanded(2, 1.5f), 2.5f);
    g.setColour(light);
    g.fillRoundedRectangle(stripe, 1.f);
    return light;
}
}
