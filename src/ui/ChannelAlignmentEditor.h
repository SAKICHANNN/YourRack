#pragma once
#include "PanelTooltip.h"
#include "EditorFaceCache.h"
#include "PanelSwitch.h"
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
    class DelayTrack;
    void timerCallback() override;
    void paintPanel(juce::Graphics&);
    juce::Rectangle<int> delayReading(int channel) const;
    EditorFaceCache<bool> panel;
    double displayedRate = 0;
    ChannelAlignmentProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    std::vector<std::unique_ptr<Knob>> knobs;
    std::array<std::unique_ptr<DelayTrack>, 2> timing;
    std::array<hifi::PanelSwitch, 2> invert;
    std::array<std::unique_ptr<juce::ButtonParameterAttachment>, 2> invertAttachments;
    juce::TextButton neutral{juce::String::fromUTF8("全部复位")};
    juce::TextButton profile{juce::String::fromUTF8("校准文件…")};
    std::unique_ptr<juce::FileChooser> profileChooser;
    juce::String profileNotice;
};
}
