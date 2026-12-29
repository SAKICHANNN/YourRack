// src/ui/TransparentToneEditor.h
#pragma once
#include "audio/TransparentToneProcessor.h"
#include "EditorFaceCache.h"
#include "ReversibleButton.h"
#include <array>
#include <memory>

namespace aura
{
// Native Transparent Tone panel: dark-glass target curve with six draggable
// gain markers above six champagne faders. Faders and markers write the same
// six host parameters; there is no second model.
class TransparentToneEditor final : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit TransparentToneEditor(TransparentToneProcessor&);
    ~TransparentToneEditor() override;
    void resized() override;
    void paint(juce::Graphics&) override;
    juce::Component* revealControl(const juce::String& id, const juce::String& query = {}, bool takeFocus = true);
    // Empty string on success, otherwise a short error description.
    juce::String screenshot(const juce::File&);

private:
    class FaderTheme final : public hifi::LookAndFeel
    {
    public:
        void drawLinearSlider(juce::Graphics&, int, int, int, int, float, float, float,
                              juce::Slider::SliderStyle, juce::Slider&) override;
    };
    class Strip;
    class Plot;
    static constexpr int toneCount = TransparentToneKernel::controlCount;
    void timerCallback() override { refreshReadouts(); }
    void refreshReadouts();
    void select(int index);
    void resetAllToNeutral();
    void updateNeutralButton(const TransparentToneProcessor::Settings&);
    juce::Rectangle<int> headerBounds() const noexcept { return {20, 14, juce::jmax(1,getWidth()-40), 56}; }
    juce::Rectangle<int> plotBounds() const noexcept
    { return {20, 78, juce::jmax(1,getWidth()-40), juce::jlimit(110,170,(getHeight()-20)/4)}; }
    juce::Rectangle<int> plateBounds() const noexcept
    {
        const int top=plotBounds().getBottom()+8;
        return {20,top,juce::jmax(1,getWidth()-40),juce::jmax(1,footerBounds().getY()-8-top)};
    }
    juce::Rectangle<int> footerBounds() const noexcept
    {
        constexpr int height = 58;
        return {20,getHeight()-20-height,juce::jmax(1,getWidth()-40),height};
    }

    TransparentToneProcessor& effect;
    FaderTheme theme;                       // declared before children: destroyed after them
    ReversibleButton neutral;
    TransparentToneProcessor::Settings beforeNeutral{};
    std::uint32_t restoreRevision = 0;
    bool canRestore = false, recalling = false;
    std::array<std::unique_ptr<Strip>, toneCount> strips;
    std::unique_ptr<Plot> plot;
    EditorFaceCache<double> face;
    void drawFace(juce::Graphics&, double rate) const;
    int selected = 0;
    TransparentToneProcessor::Settings previousValues{};
    double previousRate=0;
    bool previousFault=false,statusKnown=false;
};
}
