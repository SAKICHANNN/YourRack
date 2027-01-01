#pragma once
#include "EffectSwitchFace.h"

namespace aura::hifi
{
// Use the same contact and direction on processors and in the rack.
// Keep the toggle itself as the keyboard, host and accessibility target.
class PanelSwitch final : public juce::ToggleButton
{
public:
    void paintButton(juce::Graphics& g, bool over, bool held) override
    {
        const bool on = getToggleState();
        const bool focus = hasKeyboardFocus(true);
        const auto bounds = getLocalBounds();
        const bool caption = getWidth() > 110;
        const auto key = caption ? bounds.withWidth(62) : bounds;
        if (g.clipRegionIntersects(key))
        {
            const auto pose = controlPose(*this, isEnabled() && over, isEnabled() && held, on ? 1.f : 0.f, key);
            effectSwitchFace(g, key.withSizeKeepingCentre(key.getWidth(), juce::jmin(32, getHeight())),
                             on, true, isEnabled() ? 1.f : .54f, pose.position);
            if (focus || over || held)
            {
                g.setColour(copper.withAlpha(focus ? 1.f : .5f));
                g.drawRoundedRectangle(key.toFloat().reduced(1.f), 4.f, focus ? 1.5f : 1.f);
            }
        }
        if (caption)
            screenText(g, getButtonText(), bounds.withTrimmedLeft(76), 15.f,
                       isEnabled() ? ink : muted, juce::Justification::centredLeft);
    }
};
}
