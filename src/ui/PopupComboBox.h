#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>

namespace aura
{
// A custom popup owns its result dispatch. Special menu IDs never select items
// in the underlying ComboBox.
class PopupComboBox : public juce::ComboBox
{
public:
    std::function<bool()> customPopup;
    std::function<bool()> customPopupVisible;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;
    void showPopup() override
    {
        if (!isEnabled()) { hidePopup(); return; }
        const juce::Component::SafePointer<PopupComboBox> safe(this);
        const auto popup = customPopup;
        if (popup && popup()) return;
        if (safe && isEnabled()) juce::ComboBox::showPopup();
    }
    void showRawPopup() { if (isEnabled()) juce::ComboBox::showPopup(); }
    virtual juce::String displayText() const { return getText(); }
};

// A verified cable has one Windows playback name, but the audio engine opens
// its capture pin. Keep the pin ID, including while a native choice is pending.
class InputDeviceSelector final : public PopupComboBox
{
public:
    std::function<bool()> lookupPending;

    InputDeviceSelector()
    {
        addChildComponent(playbackLabel);
        playbackLabel.setInterceptsMouseClicks(false, false);
        playbackLabel.setAccessible(false);
    }

    juce::String displayText() const override
    {
        return playbackLabel.isVisible() ? playbackLabel.getText() : getText();
    }

    void setPlaybackCaption(int receiver, const juce::String& playback)
    {
        const bool paired = receiver > 0 && playback.isNotEmpty() && getSelectedId() == receiver;
        if (!paired && !playbackLabel.isVisible()) return;
        if (paired)
        {
            const auto pin = getText();
            if (playbackLabel.isVisible() && playbackLabel.getText() == playback && rawPin == pin) return;
            if (!playbackLabel.isVisible()) plainHelp = getTooltip();
            rawPin = pin;
            playbackLabel.setText(playback, juce::dontSendNotification);
            setTooltip(juce::String::fromUTF8("Windows 播放设备 · ") + playback + "\nYourRack · " + pin);
        }
        else setTooltip(plainHelp);
        playbackLabel.setVisible(paired);
        syncLabels();
    }

    void resized() override
    {
        PopupComboBox::resized();
        syncLabels();
    }

    void colourChanged() override
    {
        PopupComboBox::colourChanged();
        playbackLabel.setColour(juce::Label::textColourId, findColour(juce::ComboBox::textColourId));
    }

    void showPopup() override
    {
        // JUCE pre-sets menuActive on mouse down, but the custom picker owns
        // its own close callback. Release that flag before handing it control.
        if (isPopupActive() && customPopup) hidePopup();
        PopupComboBox::showPopup();
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key != juce::KeyPress::upKey && key != juce::KeyPress::downKey
            && key != juce::KeyPress::leftKey && key != juce::KeyPress::rightKey
            && key != juce::KeyPress::spaceKey && key != juce::KeyPress::returnKey)
            return PopupComboBox::keyPressed(key);
        if (isEnabled() && !isPopupActive() && !(customPopupVisible && customPopupVisible())
            && !(lookupPending && lookupPending())) showPopup();
        return true;
    }

private:
    // JUCE couples getSelectedId() to the exact text in its private label.
    // Leave both it and the native menu untouched even across catalog swaps.
    // The look and feel can recreate that label, then calls resized().
    void syncLabels()
    {
        for (auto* child : getChildren())
            if (auto* label = dynamic_cast<juce::Label*>(child); label && label != &playbackLabel)
            {
                label->setVisible(!playbackLabel.isVisible());
                if (playbackLabel.isVisible())
                {
                    playbackLabel.setBounds(label->getBounds());
                    playbackLabel.setFont(label->getFont());
                    playbackLabel.setJustificationType(label->getJustificationType());
                    playbackLabel.setBorderSize(label->getBorderSize());
                }
            }
    }
    juce::Label playbackLabel;
    juce::String rawPin, plainHelp;
};
}
