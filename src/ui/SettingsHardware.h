#pragma once
#include "Appearance.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <array>
#include <functional>

namespace aura::hifi
{
// Keep the native toggle/accessibility contract. Only its actuator travels.
class SettingsSwitch final : public juce::ToggleButton
{
public:
    using juce::ToggleButton::ToggleButton;
    void setDetail(const juce::String& line);
    void paintButton(juce::Graphics&, bool over, bool down) override;

private:
    juce::String detailLine;
};

class FinishSelector final : public juce::Component
{
public:
    FinishSelector();
    void reflect(Skin selected, bool ready);
    std::function<void(Skin)> onChoose;
    void resized() override;
    bool keyPressed(const juce::KeyPress&) override;

private:
    struct Key final : juce::TextButton
    {
        void paintButton(juce::Graphics&, bool over, bool down) override;
        Skin skin = Skin::analog;
        juce::String material;
    };
    std::array<Key, 3> choices;
};
}
