#pragma once
#include <juce_gui_basics/juce_gui_basics.h>

namespace aura::editor_test
{
// Exercise JUCE modal text commit and normal button dispatch in one gesture,
// without moving the Windows cursor or sending input to other applications.
inline bool click(juce::Button& button)
{
    auto* peer = button.getPeer();
    if (!peer || !button.isShowing()) return false;
    auto& top = peer->getComponent();
    const auto point = top.getLocalArea(&button, button.getLocalBounds()).getCentre().toFloat()
                     * top.getDesktopScaleFactor();
    using Source = juce::MouseInputSource;
    auto time = juce::Time::currentTimeMillis();
    for (int flags : {0, int(juce::ModifierKeys::leftButtonModifier), 0})
        peer->handleMouseEvent(Source::InputSourceType::mouse, point, juce::ModifierKeys(flags),
                               Source::defaultPressure, Source::defaultOrientation, ++time);
    return true;
}

inline bool typeThenClick(juce::Slider& slider, const juce::String& text, juce::Button& button)
{
    if (!slider.isShowing()) return false;
    slider.showTextBox();
    for (auto* child : slider.getChildren())
        if (auto* label = dynamic_cast<juce::Label*>(child))
            if (auto* editor = label->getCurrentTextEditor())
            {
                editor->setText(text, false);
                return click(button) && !label->isBeingEdited();
            }
    return false;
}
}
