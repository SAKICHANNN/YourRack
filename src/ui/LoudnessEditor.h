#pragma once
#include "PanelTooltip.h"
#include "EditorFaceCache.h"
#include "ReadoutChange.h"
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
    struct Reading {
        juce::String text, status;
        int lit;
        bool operator==(const Reading&) const = default;
    };
    static Reading reading(double lufs, bool show, const juce::String& status);
    std::array<Reading, 3> readings() const;
    static void paintReading(juce::Graphics&, juce::Rectangle<int>, const Reading&);
    LoudnessProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    juce::TextButton resetButton;
    LoudnessObservation observation;
    double updatedAt = 0;
    bool resetPending = false;
    EditorFaceCache<bool> fascia;
    std::array<ReadoutChange<Reading>, 3> shown;
};
}
