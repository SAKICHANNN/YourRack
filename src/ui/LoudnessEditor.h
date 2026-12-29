#pragma once
#include "PanelTooltip.h"
#include "audio/LoudnessProcessor.h"
#include "HifiLookAndFeel.h"

namespace aura {
class LoudnessEditor final : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit LoudnessEditor(LoudnessProcessor&);
    ~LoudnessEditor() override { stopTimer(); setLookAndFeel(nullptr); }
    void paint(juce::Graphics&) override;
    void resized() override;
    juce::String screenshot(const juce::File&);
private:
    void timerCallback() override;
    void refresh();
    void clearReading();
    std::array<juce::Rectangle<int>, 3> screens() const;
    void paintReading(juce::Graphics&, juce::Rectangle<int>, const juce::String&, const juce::String&, double, bool,
                      const juce::String&);
    LoudnessProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    juce::TextButton resetButton{"RESET"};
    LoudnessObservation observation;
    double updatedAt = 0;
    bool resetPending = false;
    juce::Image fascia;
};
}
