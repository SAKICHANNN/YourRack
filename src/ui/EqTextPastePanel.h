#pragma once
#include "EqTextFilePreview.h"
#include "HifiLookAndFeel.h"
#include <functional>
#include <memory>
#include <string_view>

namespace aura
{
// Modal-overlay service panel for an explicitly pasted EQ export (e.g. AutoEq GraphicEQ).
// Raw text stays editable and untouched; the shared preview parses it, never prepares DSP.
// No top-level windows, file/device/network access or clipboard writes. The clipboard is
// read only inside the '粘贴' button's onClick. Host owns the panel and defers destruction
// out of onAccept/onCancel.
class EqTextPastePanel final : public juce::Component
{
public:
    using PhaseMode = GraphicEqDesign::PhaseMode;
    explicit EqTextPastePanel(const juce::String& initialText, double processingRate = 0, bool inRack = false)
        : inserting(inRack), preview(PhaseMode::minimumPhase, processingRate)
    {
        setLookAndFeel(&theme);
        setTitle(u("粘贴的 EQ")); setComponentID("eqPastePanel");
        setWantsKeyboardFocus(false); setFocusContainerType(FocusContainerType::keyboardFocusContainer);

        editor.setComponentID("eqPasteText"); editor.setTitle(u("EQ 文本"));
        editor.setMultiLine(true, true); editor.setReturnKeyStartsNewLine(true);
        editor.setTabKeyUsedAsCharacter(false); editor.setScrollbarsShown(true);
        editor.setSelectAllWhenFocused(false); editor.setExplicitFocusOrder(1);
        editor.setFont(juce::Font(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(), 13.f, juce::Font::plain)));
        editor.setColour(juce::TextEditor::backgroundColourId, juce::Colour(0xff10100e));
        editor.setColour(juce::TextEditor::textColourId, hifi::ink);
        editor.setColour(juce::TextEditor::highlightColourId, hifi::copper.withAlpha(.45f));
        editor.setColour(juce::TextEditor::highlightedTextColourId, hifi::ink);
        editor.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
        editor.setColour(juce::TextEditor::focusedOutlineColourId, hifi::copper.withAlpha(.6f));
        editor.setColour(juce::CaretComponent::caretColourId, hifi::copper);
        editor.setTextToShowWhenEmpty(u("在此粘贴 EQ 文本"), hifi::muted);
        editor.setText(initialText, false); // raw text, no clamping; oversize is reported by the preview
        editor.onTextChange = [this] { refresh(); };
        editor.onEscapeKey = [this] { cancel(); };
        addAndMakeVisible(editor);

        auto setup = [this](juce::TextButton& b, const char* id, const char* text, int order)
        { b.setComponentID(id); b.setButtonText(u(text)); b.setExplicitFocusOrder(order); addAndMakeVisible(b); };
        setup(minimum, "eqPasteMinimum", "最小相位", 2); setup(linearButton, "eqPasteLinear", "线性相位", 3);
        setup(shortLinearButton, "eqPasteShortLinear", "短延迟线性相位", 4);
        setup(paste, "eqPastePaste", "粘贴", 5); setup(cancelButton, "eqPasteCancel", "取消", 6);
        setup(applyButton, "eqPasteApply", inserting ? "串联插入" : "导入为新声音", 7);
        for (auto* b : {&minimum, &linearButton, &shortLinearButton})
        { b->setClickingTogglesState(true); b->setRadioGroupId(9540); }
        minimum.setToggleState(true, juce::dontSendNotification);
        minimum.onClick = [this] { setPhase(PhaseMode::minimumPhase); };
        linearButton.onClick = [this] { setPhase(PhaseMode::linearPhase); };
        shortLinearButton.onClick = [this] { setPhase(PhaseMode::shortLinearPhase); };
        // Explicit user action only; never read in the constructor or a timer.
        paste.onClick = [this]
        {
            editor.setText(juce::SystemClipboard::getTextFromClipboard(), false);
            refresh(); editor.grabKeyboardFocus();
        };
        cancelButton.onClick = [this] { cancel(); };
        applyButton.onClick = [this] { apply(); };

        addAndMakeVisible(preview); setSize(900, 560); refresh();
    }
    ~EqTextPastePanel() override { setLookAndFeel(nullptr); }

    std::function<void(juce::String, PhaseMode)> onAccept;
    std::function<void()> onCancel;
    juce::String getText() const { return editor.getText(); }
    PhaseMode phaseMode() const noexcept { return preview.phaseMode(); }
    void setProcessingRate(double rate) { preview.setProcessingRate(rate); }
    bool isLinearPhase() const noexcept { return GraphicEqDesign::isLinearPhase(phaseMode()); }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key != juce::KeyPress::escapeKey) return false;
        cancel(); return true;
    }
    void paint(juce::Graphics& g) override
    {
        hifi::machineShell(g, getLocalBounds(), hifi::MachineFinish::pewter, float(getHeight()));
        hifi::lacquerGlass(g, header.toFloat(), 3);
        auto inner = header.reduced(10, 5);
        hifi::screenLabel(g, "EQ / PASTE", inner.removeFromTop(14), 10, hifi::copper);
        hifi::screenText(g, u("粘贴的 EQ"), inner.removeFromLeft(220), 14, hifi::ink, juce::Justification::centredLeft, 1);
        hifi::screenText(g, u(inserting ? "GraphicEQ / 参数 EQ · 插入当前接线" : "GraphicEQ / 参数 EQ · 替换整个组合"), inner, 10, hifi::muted,
                         juce::Justification::centredRight, 2);
        hifi::screenLabel(g, u("相位"), phaseLabel, 10, hifi::muted);
        hifi::lacquerGlass(g, editorFrame.toFloat(), 3);
        hifi::screenLabel(g, juce::String(bytes) + " / " + juce::String(limit) + " B", counter, 10,
                          bytes > limit ? hifi::copper : hifi::muted);
    }
    void resized() override
    {
        auto r = getLocalBounds().reduced(14);
        header = r.removeFromTop(44); r.removeFromTop(8);
        auto row = r.removeFromTop(32); r.removeFromTop(8);
        auto footer = r.removeFromBottom(36); r.removeFromBottom(8);
        phaseLabel = row.removeFromLeft(56);
        paste.setBounds(row.removeFromRight(88));
        row.removeFromRight(6);
        const auto phaseButtonWidth = juce::jlimit(0, 132, (row.getWidth() - 12) / 3);
        minimum.setBounds(row.removeFromLeft(phaseButtonWidth)); row.removeFromLeft(6);
        linearButton.setBounds(row.removeFromLeft(phaseButtonWidth)); row.removeFromLeft(6);
        shortLinearButton.setBounds(row.removeFromLeft(phaseButtonWidth));
        applyButton.setBounds(footer.removeFromRight(120)); footer.removeFromRight(8);
        cancelButton.setBounds(footer.removeFromRight(100));
        counter = footer.withTrimmedRight(8);
        juce::Rectangle<int> left, right;
        if (r.getWidth() >= 640)
        { left = r.removeFromLeft(juce::jmax(300, r.getWidth() / 2 - 5)); r.removeFromLeft(10); right = r; }
        else
        { left = r.removeFromTop(r.getHeight() / 2 - 5); r.removeFromTop(10); right = r; }
        editorFrame = left; editor.setBounds(left.reduced(6));
        preview.setBounds(right);
    }

private:
    friend juce::var runBuiltinEditorTests(const juce::File&);
    static constexpr int limit = 64 * 1024;
    static juce::String u(const char* text) { return juce::String::fromUTF8(text); }
    void setPhase(PhaseMode phase)
    {
        preview.setPastedPhase(phase); refresh();
    }
    // Reparses the current editor text; returns whether it may be applied right now.
    bool refresh()
    {
        const auto text = editor.getText();
        bytes = int(text.getNumBytesAsUTF8());
        preview.previewText(std::string_view(text.toRawUTF8(), size_t(bytes)), u("粘贴的 EQ"));
        const auto phase = phaseMode();
        minimum.setToggleState(phase == PhaseMode::minimumPhase, juce::dontSendNotification);
        linearButton.setToggleState(phase == PhaseMode::linearPhase, juce::dontSendNotification);
        shortLinearButton.setToggleState(phase == PhaseMode::shortLinearPhase, juce::dontSendNotification);
        const bool ok = bytes > 0 && bytes <= limit && preview.validText();
        applyButton.setEnabled(ok && !finished);
        repaint(); return ok;
    }
    void apply()
    {
        if (finished || !refresh()) return; // revalidate at click time
        finished = true; applyButton.setEnabled(false);
        auto callback = onAccept; const auto text = editor.getText(); const auto phase = phaseMode();
        if (callback) callback(text, phase);
    }
    void cancel()
    {
        if (finished) return;
        finished = true; applyButton.setEnabled(false);
        auto callback = onCancel;
        if (callback) callback();
    }

    hifi::LookAndFeel theme; // declared first: destroyed after every child that uses it
    const bool inserting;
    bool finished = false;
    int bytes = 0;
    juce::Rectangle<int> header, phaseLabel, editorFrame, counter;
    juce::TextEditor editor;
    juce::TextButton minimum, linearButton, shortLinearButton, paste, cancelButton, applyButton;
    EqTextFilePreview preview;
};
}
