#pragma once
#include "PanelTooltip.h"
#include "EditorFaceCache.h"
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
    juce::Rectangle<float> plot() const;
    void mouseMove(const juce::MouseEvent&) override;
    void mouseExit(const juce::MouseEvent&) override;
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
    public:
        explicit DisplayButton(bool popup) : hasMenu(popup) {}
    private:
        const bool hasMenu;
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            hifi::inset(g, getLocalBounds());
            const auto pose = hifi::controlPose(*this, over || hasKeyboardFocus(false), down);
            auto caption = getLocalBounds().reduced(7, 3);
            const auto arrow = caption.removeFromRight(12);
            const auto ink = findColour(juce::TextButton::textColourOffId).withAlpha(isEnabled() ? 1.f : .5f);
            hifi::screenText(g, getButtonText(), caption, 13.f, ink, juce::Justification::centred);
            g.setColour(ink.withAlpha(.50f + .47f * pose.light));
            const auto mid = arrow.toFloat().getCentre().translated(0.f, 1.5f * pose.press);
            if (hasMenu && isEnabled())
            {
                g.drawLine(mid.x - 4.f, mid.y - 1.f, mid.x, mid.y + 2.f, 1.5f);
                g.drawLine(mid.x, mid.y + 2.f, mid.x + 4.f, mid.y - 1.f, 1.5f);
            }
            else if (!hasMenu)
            {
                g.drawRoundedRectangle(mid.x - 7.f, mid.y - 4.f, 14.f, 8.f, 4.f, 1.f);
                g.fillEllipse(mid.x + (getToggleState() ? .5f : -5.5f), mid.y - 2.5f, 5.f, 5.f);
            }
            g.setColour(hifi::accent.withAlpha(.65f * pose.light));
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(.5f), 4.f, 1.f);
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
    juce::Rectangle<int> display() const;
    juce::Rectangle<int> statusArea() const;
    void paintPanel(juce::Graphics&, double rate);
    void trackHandle(bool hovering);
    void repaintCurve();
    EditorFaceCache<double> panel;
    std::optional<bool> displayedDetector;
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
    juce::TextButton reset;
    DisplayButton peak{true}, detector{false};
    juce::RangedAudioParameter* detectorParameter = nullptr;
    bool dragging = false, handleHover = false;
    juce::Point<float> grabOffset;
};
}
