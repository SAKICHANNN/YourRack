#pragma once
#include "PanelTooltip.h"
#include "audio/CrossfeedProcessor.h"
#include "HifiLookAndFeel.h"
#include <memory>
#include <vector>
#include <atomic>

namespace aura
{
class CrossfeedEditor final : public juce::AudioProcessorEditor, private juce::Timer, private juce::AudioProcessorParameter::Listener
{
public:
    explicit CrossfeedEditor(CrossfeedProcessor&);
    ~CrossfeedEditor() override;
    void resized() override;
    void paint(juce::Graphics&) override;
    juce::String screenshot(const juce::File&);
    juce::String saveProfile(const juce::File&);
    juce::String loadProfile(const juce::File&);
private:
    class Knob;
    void timerCallback() override { refreshComparison(); repaint(); }
    void refreshComparison();
    void disableCrossfeed();
    void restoreCrossfeed();
    void parameterValueChanged(int, float) override { feedChanges.fetch_add(1, std::memory_order_relaxed); }
    void parameterGestureChanged(int, bool) override {}
    void chooseProfile(bool saving);
    CrossfeedProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    std::vector<std::unique_ptr<Knob>> knobs;
    juce::TextButton neutral{"NEUTRAL"};
    juce::TextButton direct{juce::String::fromUTF8("关闭串音")}, recall{juce::String::fromUTF8("返回串音")};
    juce::RangedAudioParameter* feedParameter = nullptr;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    std::atomic<uint64_t> feedChanges{0};
    uint64_t recallGeneration = 0;
    float recallFeed = 0;
    bool recallAvailable = false;
    juce::TextButton load{"LOAD"}, save{"SAVE"};
    juce::TextButton details;
    bool detailsOpen = false;
    std::unique_ptr<juce::FileChooser> profileChooser;
    juce::String profileNotice;
};
}
