#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include "HifiLookAndFeel.h"

namespace aura
{
// Pinned JUCE's native LV2 wrapper may edit the plugin instance without an
// immediate host patch-cache response. Keep visible edits on HostedParameter
// APIs until that native state synchronization has been qualified.
class Lv2ParameterEditor final : public juce::Component
{
public:
    explicit Lv2ParameterEditor(juce::AudioProcessor& processor)
        : title(processor.getName().isNotEmpty() ? processor.getName() : juce::String("LV2")), editor(processor)
    {
        note.setText(juce::String::fromUTF8("LV2 通用参数编辑器：尚未同步的参数可能显示默认值。\n未修改的原插件状态会保留，修改值将用于会话恢复。"), juce::dontSendNotification);
        note.setColour(juce::Label::textColourId, screenInk);
        note.setColour(juce::Label::backgroundColourId, juce::Colours::transparentBlack);
        note.setColour(juce::Label::outlineColourId, juce::Colours::transparentBlack);
        note.setBorderSize({4, 10, 4, 10});
        note.setFont(juce::Font(juce::FontOptions(13.0f)));
        note.getProperties().set("auraPixelDisplay", true);
        setTitle(title + juce::String::fromUTF8(" · LV2 参数"));
        addAndMakeVisible(note); addAndMakeVisible(editor);
        setLookAndFeel(&theme);
        setSize(juce::jmax(480, editor.getWidth() + 2 * margin), editor.getHeight() + headerHeight + margin);
    }
    ~Lv2ParameterEditor() override { setLookAndFeel(nullptr); }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(1));
        const auto plate = plateBox.toFloat();
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xffc9c4b5), plate.getX(), plate.getY(),
            juce::Colour(0xff9b968a), plate.getX(), plate.getBottom(), false));
        g.fillRoundedRectangle(plate, 3.0f);
        g.setColour(juce::Colour(0xff5c5850)); g.drawRoundedRectangle(plate.reduced(.5f), 3.0f, 1.0f);
        g.setColour(juce::Colour(0xffe6e2d6).withAlpha(.6f));
        g.drawHorizontalLine(plateBox.getY() + 1, plate.getX() + 3.0f, plate.getRight() - 3.0f);
        auto legend = plateBox.reduced(12, 0);
        const auto tag = legend.removeFromRight(juce::jmin(96, legend.getWidth() / 3));
        hifi::glowText(g, title, legend, juce::Font(juce::FontOptions(14.0f)),
            juce::Colour(0xff1d1c19), juce::Justification::centredLeft);
        hifi::glowText(g, juce::String::fromUTF8("LV2 参数"), tag, juce::Font(juce::FontOptions(11.0f)),
            juce::Colour(0xff3d3a32), juce::Justification::centredRight);
        hifi::inset(g, screenBox); hifi::inset(g, editorBox.expanded(2));
    }
    void resized() override
    {
        plateBox = {margin, 8, juce::jmax(1, getWidth() - 2 * margin), 24};
        screenBox = {margin, 38, plateBox.getWidth(), 50};
        note.setBounds(screenBox);
        editorBox = {margin, headerHeight, plateBox.getWidth(), juce::jmax(1, getHeight() - headerHeight - margin)};
        editor.setBounds(editorBox);
    }
private:
    static constexpr int margin = 8, headerHeight = 96;
    inline static const juce::Colour screenInk{0xffebcea1};
    struct Theme final : hifi::LookAndFeel
    {
        Theme()
        {
            setColour(juce::ResizableWindow::backgroundColourId, juce::Colour(0xff2a3033));
            setColour(juce::TreeView::backgroundColourId, juce::Colour(0xff2a3033));
            setColour(juce::Label::textColourId, hifi::ink);
        }
        void drawLabel(juce::Graphics& g, juce::Label& label) override
        {
            if (label.isBeingEdited() || bool(label.getProperties()["auraPixelDisplay"]))
            { hifi::LookAndFeel::drawLabel(g, label); return; }
            const auto* parent = label.getParentComponent();
            if (dynamic_cast<const juce::ComboBox*>(parent))
            { hifi::LookAndFeel::drawLabel(g, label); return; }
            // JUCE's TreeView creates/recycles generic rows while scrolling.
            // Classify at paint time, never mutate controls or parameter state.
            bool valueReadout = false;
            if (parent)
                for (auto* sibling : parent->getChildren())
                    valueReadout |= dynamic_cast<juce::Slider*>(sibling) != nullptr;
            if (!valueReadout) { juce::LookAndFeel_V4::drawLabel(g, label); return; }
            hifi::inset(g, label.getLocalBounds());
            hifi::screenText(g, label.getText(), label.getLocalBounds().reduced(4, 1), 13.0f,
                screenInk.withMultipliedAlpha(label.isEnabled() ? 1.0f : .62f), label.getJustificationType());
        }
    };
    // The theme outlives every component using it; no parameter callback changes.
    Theme theme;
    juce::String title;
    juce::Label note;
    juce::GenericAudioProcessorEditor editor;
    juce::Rectangle<int> plateBox, screenBox, editorBox;
};
}
