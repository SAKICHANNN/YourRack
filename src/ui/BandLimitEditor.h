#pragma once
#include "PanelTooltip.h"
#include <array>
#include "EditorFaceCache.h"
#include "ReadoutChange.h"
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
    void mouseMove(const juce::MouseEvent&) override;
    void mouseExit(const juce::MouseEvent&) override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseDoubleClick(const juce::MouseEvent&) override;
    juce::String screenshot(const juce::File&);
private:
    friend juce::var runBuiltinEditorTests(const juce::File&);
    class CutControls;
    struct Response
    {
        BandLimitSettings settings;
        double prepared;
        bool operator==(const Response&) const = default;
        double rate() const { return prepared > 0 ? prepared : 48000.; }
    };
    Response response() const { return {effect.settings(), effect.sampleRate()}; }
    int sideWidth() const { return juce::jlimit(174, 244, (getWidth() - 64) / 4); }
    juce::Rectangle<int> display() const
    {
        const int edge = sideWidth() + 38;
        return {edge, 52, getWidth() - 2 * edge, getHeight() - 106};
    }
    juce::Rectangle<int> status() const { return {28, getHeight() - 46, getWidth() - 56, 30}; }
    void paintFace(juce::Graphics&, const Response&);
    void refreshResponse();
    juce::Point<float> cutPoint(int, const Response&) const;
    EditorFaceCache<double> face;
    ReadoutChange<Response> shown;
    void timerCallback() override;
    double displayRate() const noexcept;
    juce::Rectangle<float> plot() const;
    juce::Point<float> cutPoint(int) const;
    struct Handle { juce::Point<float> point; juce::Rectangle<int> label; };
    using Handles = std::array<Handle, 2>;
    Handles handles(const Response&) const;
    static int hit(juce::Point<float>, const Handles&);
    void endDrag();
    float downX = 0, originX = 0, originalHz = 0;
    int dragging = -1;
    BandLimitProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 600};
    std::array<std::unique_ptr<CutControls>, 2> cuts;
};
}
