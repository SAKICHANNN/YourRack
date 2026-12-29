#pragma once
#include "PanelTooltip.h"
#include "audio/DynamicEqProcessor.h"
#include "SignalMeterStyle.h"
#include <memory>
#include <optional>

namespace aura
{
class DynamicEqEditor final : public juce::AudioProcessorEditor, public juce::SettableTooltipClient, private juce::Timer
{
public:
    explicit DynamicEqEditor(DynamicEqProcessor&);
    ~DynamicEqEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseDoubleClick(const juce::MouseEvent&) override;
    void mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    juce::String screenshot(const juce::File&);
    static double responseDb(double rate, double centre, double q, double cutDb, double hz, double outputTrimDb = 0) noexcept;
private:
    class DisplayButton final : public juce::TextButton
    {
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            hifi::inset(g, getLocalBounds());
            hifi::screenText(g, getButtonText(), getLocalBounds().reduced(4), 12.f,
                findColour(juce::TextButton::textColourOffId).withAlpha(isEnabled() ? 1.f : .4f));
            if (over || down || hasKeyboardFocus(false))
            { g.setColour(hifi::accent.withAlpha(.5f)); g.drawRect(getLocalBounds(), 1); }
        }
    };
    void timerCallback() override;
    void refreshPeak();
    void showOutputPeakMenu();
    void refreshDetectorMode();
    void endGesture();
    void dragTo(juce::Point<float>);
    float plain(std::size_t) const;
    double displayRate() const;
    double minimumDb() const;
    juce::Rectangle<float> plot() const;
    std::optional<juce::Point<float>> curveHandle() const;
    struct CurveKey
    {
        juce::Rectangle<float> bounds;
        double rate, minimum, frequency, q, cut, trim;
        bool operator==(const CurveKey&) const = default;
    };
    struct CurveCache
    {
        std::optional<CurveKey> key;
        juce::Path path;
    };
    CurveCache targetCurve, appliedCurve;
    struct CurveBasisKey
    {
        double rate, frequency, q;
        bool operator==(const CurveBasisKey&) const = default;
    };
    std::optional<CurveBasisKey> curveBasisKey;
    std::array<double, 513> curveBandPower{};
    struct DisplayState
    {
        double rate;
        float frequency, q, range, trim, reduction, appliedTrim;
        bool prepared, morphing, failed;
        bool operator==(const DisplayState&) const = default;
    };
    std::optional<DisplayState> displayed;
    DynamicEqProcessor& effect;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    std::array<juce::RangedAudioParameter*, 8> parameters{};
    std::array<MeteredSlider, 8> knobs;
    std::vector<std::unique_ptr<juce::SliderParameterAttachment>> attachments;
    juce::TextButton reset{"RESET"};
    DisplayButton peak, detector;
    juce::RangedAudioParameter* detectorParameter = nullptr;
    bool dragging = false;
    juce::Point<float> grabOffset;
};
}
