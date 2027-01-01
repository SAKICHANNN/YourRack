#pragma once
#include "HifiLookAndFeel.h"

namespace aura::hifi
{
// A bank of real radio buttons, seated in one dark bezel. Each key owns
// its keyboard focus and hit area, including the seam between keys.
class LibraryKey final : public juce::TextButton
{
public:
    LibraryKey()
    {
        setOpaque(true);
        setWantsKeyboardFocus(true);
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }

    std::function<bool(int)> navigate;
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key.getModifiers().getRawFlags() == 0 && navigate && navigate(key.getKeyCode())) return true;
        return juce::TextButton::keyPressed(key);
    }

    void paintButton(juce::Graphics& g, bool over, bool down) override
    {
        const auto pose = controlPose(*this, over, down);
        const bool active = getToggleState();
        g.fillAll(juce::Colour(0xff0c0e0d));
        const auto face = getLocalBounds().toFloat().reduced(1.f, 1.f).translated(0.f, pose.press);
        const auto baseColour = active ? juce::Colour(0xff473629) : juce::Colour(0xff242826);
        const auto light = baseColour.interpolatedWith(ink, .105f * pose.light);
        g.setGradientFill(juce::ColourGradient(light.brighter(.08f), 0, face.getY(),
                                               light.darker(.22f), 0, face.getBottom(), false));
        g.fillRoundedRectangle(face, 2.f);
        g.setColour((active ? copper : ink).withAlpha(active ? .50f : .13f));
        g.fillRect(face.reduced(2.f, 0).withHeight(1.f));
        if (hasKeyboardFocus(false))
        {
            g.setColour(ink.withAlpha(.82f));
            g.drawRoundedRectangle(face.reduced(.75f), 2.f, 1.3f);
        }
        const auto legend = active ? copper.brighter(.65f) : accent.interpolatedWith(ink, pose.light);
        screenText(g, getButtonText(), getLocalBounds().reduced(3, 0).translated(0, juce::roundToInt(pose.press)),
                   14.5f, legend.withMultipliedAlpha(isEnabled() ? 1.f : .45f), juce::Justification::centred);
    }
};

// Only this opaque six-pixel slot repaints in flight. The result list
// changes immediately. Paint never selects a group or moves its buttons.
class LibraryLamp final : public juce::Component
{
public:
    LibraryLamp()
    {
        setOpaque(true);
        setInterceptsMouseClicks(false, false);
        setAccessible(false);
    }
    void follow(juce::Rectangle<int> bank, juce::Rectangle<int> key)
    {
        const auto next = key.isEmpty() ? juce::Rectangle<int>{} : key.translated(-bank.getX(), 0);
        if (next != target)
        {
            target = next;
            repaint();
        }
        setBounds(bank.getX(), bank.getBottom(), bank.getWidth(), 6);
        setVisible(!target.isEmpty());
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff0c0e0d));
        if (target.isEmpty()) return;
        const auto pose = controlPose(*this, false, false, float(target.getCentreX()));
        const auto centre = .5f * (pose.position + pose.trailing);
        const auto width = .62f * target.getWidth() + std::abs(pose.position - pose.trailing);
        const juce::Rectangle<float> needle(centre - width * .5f, 1.5f, width, 2.0f);
        g.setColour(copper.withAlpha(.17f));
        g.fillRoundedRectangle(needle.expanded(3.f, 1.5f), 2.5f);
        g.setColour(copper.brighter(.37f));
        g.fillRoundedRectangle(needle, 1.f);
        g.setColour(ink.withAlpha(.7f));
        g.fillRect(needle.reduced(1.f, .5f));
    }

private:
    juce::Rectangle<int> target;
};
}
