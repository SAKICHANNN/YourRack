#pragma once
#include "PanelTooltip.h"
#include "audio/CrossfeedProcessor.h"
#include "EditorFaceCache.h"
#include <array>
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
    static constexpr int minimumWidth = 678, minimumHeight = 350;
private:
    class Knob;
    void timerCallback() override;
    void refreshComparison();
    void disableCrossfeed();
    void restoreCrossfeed();
    void parameterValueChanged(int, float) override { feedChanges.fetch_add(1, std::memory_order_relaxed); }
    void parameterGestureChanged(int, bool) override {}
    void chooseProfile(bool saving);
    void paintResponse(juce::Graphics&, CrossfeedSettings, double);
    void paintListening(juce::Graphics&, CrossfeedSettings) const;
    CrossfeedProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    std::vector<std::unique_ptr<Knob>> knobs;
    juce::TextButton neutral{juce::String::fromUTF8("恢复默认")};
    juce::TextButton direct{juce::String::fromUTF8("关闭混合")}, recall{juce::String::fromUTF8("恢复串音")};
    juce::TextButton example{juce::String::fromUTF8("设为 12%")};
    juce::RangedAudioParameter* feedParameter = nullptr;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    std::atomic<uint64_t> feedChanges{0};
    uint64_t recallGeneration = 0;
    float recallFeed = 0;
    bool recallAvailable = false;
    juce::TextButton load{juce::String::fromUTF8("载入参数…")}, save{juce::String::fromUTF8("保存参数…")};
    juce::TextButton details;
    bool detailsOpen = false;
    std::unique_ptr<juce::FileChooser> profileChooser;
    juce::String profileNotice;
    EditorFaceCache<bool> chassis;
    juce::Rectangle<int> display, heading, fileStatus;
    CrossfeedSettings shown;
    double shownRate = -1;
    int stillTicks = 0;
    std::array<juce::Path, 3> curves;
    juce::Rectangle<int> plotted;
    CrossfeedSettings plottedSettings;
    double plottedRate = -1;
};
}
