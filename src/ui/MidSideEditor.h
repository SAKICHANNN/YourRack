#pragma once
#include "audio/MidSideProcessor.h"
#include "HifiLookAndFeel.h"

namespace aura {
class MidSideEditor final : public juce::AudioProcessorEditor, public juce::SettableTooltipClient, private juce::Timer {
public:
    explicit MidSideEditor(MidSideProcessor&);
    ~MidSideEditor() override;
    void paint(juce::Graphics&) override;
    juce::String screenshot(const juce::File&);
private:
    void timerCallback() override;
    MidSideProcessor& effect;
    MidSideProcessor::MatrixPeaks displayedPeaks{-1.f, -1.f, -1.f, -1.f};
    unsigned lastState = 0;
};
}
