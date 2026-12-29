#pragma once
#include <juce_gui_basics/juce_gui_basics.h>

namespace aura
{
// Closing a JUCE slider's modal text box can change an Undo button back
// into Reset or Copy before the same mouse-down reaches the button. That
// gesture may commit the typed value, but must not invoke the new action.
class ReversibleButton final : public juce::TextButton
{
public:
    bool setAction(const juce::String& caption, bool enabled = true)
    {
        const bool renamed = getButtonText() != caption;
        if ((renamed || (enabled && !isEnabled())) && isMouseButtonDown())
            changedDuringPress = juce::Desktop::getInstance().getMouseButtonClickCounter();
        setEnabled(enabled);
        if (renamed)
        {
            setButtonText(caption);
            setTitle(caption);
        }
        return renamed;
    }

private:
    void mouseUp(const juce::MouseEvent& event) override
    {
        if (changedDuringPress == juce::Desktop::getInstance().getMouseButtonClickCounter())
            setState(buttonNormal);
        juce::TextButton::mouseUp(event);
    }

    int changedDuringPress = -1;
};
}
