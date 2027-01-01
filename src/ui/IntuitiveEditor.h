// src/ui/IntuitiveEditor.h
#pragma once
#include "PanelTooltip.h"
#include "audio/IntuitiveProcessor.h"
#include "EditorFaceCache.h"
#include "ReversibleButton.h"
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

namespace aura
{
// Native 48-control voicing panel: six banks of eight signed [-1,1] macros.
// A search can put strips from different banks side by side. All 48 stay
// attached to the same parameters for the editor's lifetime.
class IntuitiveEditor final : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit IntuitiveEditor(IntuitiveProcessor&);
    ~IntuitiveEditor() override;
    void resized() override;
    void paint(juce::Graphics&) override;
    bool keyPressed(const juce::KeyPress&) override;
    juce::Component* revealControl(const juce::String& id, const juce::String& query, bool takeFocus = true);
    int selectedBank() const noexcept { return filtered && selected < controlCount ? bankOf[selected] : currentBank; }
    void showBank(int bank);
    // Literal names and aliases, listening requests or topics, and 已调 / changed.
    std::vector<std::size_t> searchMatches(const juce::String&) const;
    juce::String screenshot(const juce::File&);

private:
    class FaderTheme final : public hifi::LookAndFeel
    {
    public:
        static bool roomForDirections(const juce::Slider& slider) noexcept
        {
            return slider.getSliderStyle() == juce::Slider::LinearVertical && slider.getHeight() >= 240;
        }
        int getSliderThumbRadius(juce::Slider& slider) override
        {
            // Keep the same travel on every strip even when only one pair
            // of direction labels is visible. Selection cannot move a cap.
            return roomForDirections(slider) ? 32 : hifi::LookAndFeel::getSliderThumbRadius(slider);
        }
        void drawLinearSlider(juce::Graphics&, int, int, int, int, float, float, float,
                              juce::Slider::SliderStyle, juce::Slider&) override;
        void drawButtonBackground(juce::Graphics&, juce::Button&, const juce::Colour&, bool, bool) override;
        void drawButtonText(juce::Graphics&, juce::TextButton&, bool, bool) override;
        void drawComboBox(juce::Graphics&, int, int, bool, int, int, int, int, juce::ComboBox&) override;
    };
    class Knob;
    static constexpr std::size_t controlCount = IntuitiveKernel::controlCount;
    static constexpr int bankCount = 6;
    void timerCallback() override;
    void refreshBank();
    void selectControl(std::size_t index);
    void locate(std::size_t index, bool takeFocus = true);
    enum class Review { none, adjusted, differences };
    void updateResults(Review mode = Review::none, juce::String fromTopic = {}, bool viaTopics = false);
    void updateQuestions(const juce::String& text, const juce::String& fromTopic);
    void chooseQuestion(std::size_t);
    void backFromSearch();
    void arrangeResults(std::size_t focus = controlCount);
    void clearSearch();
    void refreshTargets();
    void paintTargets(juce::Graphics&);
    void drawFace(juce::Graphics&) const;
    struct PlateLayout
    {
        juce::Rectangle<int> strips, glass;
        int count;
        bool operator==(const PlateLayout&) const = default;
    };
    EditorFaceCache<PlateLayout> face;
    juce::Rectangle<int> targetRow(int) const;
    void resetAllToNeutral();
    void refreshNeutralAction();
    void refreshComparison();
    void showComparison(bool);
    bool refreshNavigation();
    void refreshAdjustedBanks();
    void refreshBankCaptions();
    juce::Rectangle<int> headerBounds() const noexcept { return {12, 10, juce::jmax(1, getWidth() - 24), 66}; }
    // At the 350px minimum, retain 220px for each strip (120px travel).
    // Recover four pixels from each gap before using two of the bottom lip.
    int compactSpace() const noexcept { return juce::jlimit(0, 10, 360 - getHeight()); }
    juce::Rectangle<int> footerBounds() const noexcept
    {
        return {12, getHeight() - 48 + juce::jmax(0, compactSpace() - 8), juce::jmax(1, getWidth() - 24), 36};
    }
    juce::Rectangle<int> faderBounds() const noexcept
    {
        const int extra = compactSpace();
        return {12, 84 - juce::jmin(4, extra / 2), juce::jmax(1, getWidth() - 24), juce::jmax(1, getHeight() - 140 + extra)};
    }

    IntuitiveProcessor& effect;
    FaderTheme theme;
    PanelTooltip tooltips{this, 650};
    std::array<int, controlCount> bankOf{}, slotOf{};
    std::array<juce::RangedAudioParameter*, controlCount> parameters{};
    std::array<std::unique_ptr<Knob>, controlCount> knobs;
    std::array<bool, controlCount> adjustedFaders{};
    std::array<juce::TextButton, bankCount> bankButtons;
    juce::TextButton browse;
    std::array<juce::TextButton, 8> topicButtons;
    bool browsing = false;
    std::array<juce::TextButton, 3> questionButtons;
    juce::String topicText, chosenQuestion;
    ReversibleButton neutral, copyComparison;
    juce::TextButton compareA{"A"}, compareB{"B"}, differences, comparisonTools;
    bool comparing = false;
    int differenceCount = -1;
    juce::TextEditor searchEditor;
    juce::TextButton clearQuery, review;
    // One match in the everyday view is already the real fader. These
    // two contacts nudge that same attachment, with a local return point.
    ReversibleButton less, more, restoreStep;
    juce::String stepQuery;
    std::size_t stepIndex = controlCount;
    struct StepRecall { int bank, before, after; };
    std::optional<StepRecall> stepRecall;
    void layoutSteps();
    void refreshSteps();
    void stepBy(int sign);
    juce::Rectangle<int> stepArea() const;
    void paintSteps(juce::Graphics&) const;
    bool stepping = false;
    juce::ComboBox results;
    bool filtered = false, reviewing = false;
    std::size_t savedSelection = 0, firstMatch = 0;
    std::vector<std::size_t> matchesOnRack;
    juce::Rectangle<int> stripArea, targetArea;
    int stripCount = 8, targetBank = -1;
    std::array<IntuitiveProcessor::Settings, 2> targets{};
    juce::Label stateLabel;
    juce::Rectangle<int> titleBounds;
    juce::StringArray footerLines;
    int footerTextWidth = -1;
    std::size_t footerControl = controlCount, previewControl = controlCount;
    int currentBank = 0;
    std::size_t selected = 0;
    IntuitiveProcessor::Settings beforeNeutral{};
    std::optional<IntuitiveProcessor::VoicingCopyUndo> copyUndo;
    bool recallingTargets = false;
    bool neutralRecallAvailable = false;
    int neutralRecallBank = 0;
};
}
