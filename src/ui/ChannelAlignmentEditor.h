#pragma once
#include "PanelTooltip.h"
#include "audio/ChannelAlignmentProcessor.h"
#include "HifiLookAndFeel.h"
#include <array>
#include <memory>
#include <vector>

namespace aura
{
class ChannelAlignmentEditor final : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit ChannelAlignmentEditor(ChannelAlignmentProcessor&);
    ~ChannelAlignmentEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    juce::String saveProfile(const juce::File&) const;
    juce::String loadProfile(const juce::File&);
    juce::String screenshot(const juce::File&);
private:
    class Knob;
    void showProfileMenu();
    void chooseProfile(bool save);
    void timerCallback() override { repaint(); }
    ChannelAlignmentProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    std::vector<std::unique_ptr<Knob>> knobs;
    std::array<juce::ToggleButton, 2> invert;
    std::array<std::unique_ptr<juce::ButtonParameterAttachment>, 2> invertAttachments;
    juce::TextButton neutral{"NEUTRAL"};
    juce::TextButton profile{juce::String::fromUTF8("校准文件…")};
    std::unique_ptr<juce::FileChooser> profileChooser;
    juce::String profileNotice;
};
}
