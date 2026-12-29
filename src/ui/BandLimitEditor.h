#pragma once
#include "PanelTooltip.h"
#include "audio/BandLimitProcessor.h"
#include "HifiLookAndFeel.h"

namespace aura
{
class BandLimitEditor final : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit BandLimitEditor(BandLimitProcessor&);
    ~BandLimitEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseDoubleClick(const juce::MouseEvent&) override;
    juce::String screenshot(const juce::File&);
private:
    friend juce::var runBuiltinEditorTests(const juce::File&);
    class CutControls;
    void timerCallback() override;
    double displayRate() const noexcept;
    juce::Rectangle<float> plot() const;
    juce::Point<float> cutPoint(int) const;
    void endDrag();
    int dragging = -1;
    BandLimitProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 600};
    std::array<std::unique_ptr<CutControls>, 2> cuts;
};
}
