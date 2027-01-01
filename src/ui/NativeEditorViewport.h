#pragma once
#include "BuiltinEditor.h"
#include "BandLimitEditor.h"
#include "ChannelAlignmentEditor.h"
#include "LoudnessEditor.h"
#include "SpectrumEditor.h"
#include "ParametricEqEditor.h"
#include "GraphicEqEditor.h"
#include "CrossfeedEditor.h"
#include "MatrixIrEditor.h"
#include "IntuitiveEditor.h"
#include "TransparentToneEditor.h"
#include "Lv2ParameterEditor.h"
#include "PanelViewport.h"
#if defined(AURA_DYNAMIC_EQ_EDITOR)
#include "DynamicEqEditor.h"
#endif

namespace aura
{
// Only call for an explicit open, after any active editor has been released.
// In JUCE's VST3 wrapper hasEditor() itself creates a vendor IPlugView and
// immediately releases it. Let the actual creation decide whether to use the
// native view. Callers keep their existing generic fallback and LV2 path.
inline juce::AudioProcessorEditor* openRequestedEditor(juce::AudioProcessor& processor, const juce::String& format)
{
    if (format != "VST3" && !processor.hasEditor()) return nullptr;
    return processor.createEditorAndMakeActive();
}

// Explicitly responsive owned editors fit the available space. Other editors
// retain their original geometry and focus/scroll access without DSP changes.
class NativeEditorViewport final : public juce::Component, private juce::FocusChangeListener, private juce::ComponentListener
{
public:
    NativeEditorViewport(juce::AudioProcessorEditor* content, juce::Point<int> size)
        : editor(content)
    {
        theme.setColour(juce::ScrollBar::thumbColourId, hifi::accent.withAlpha(.65f));
        theme.setColour(juce::ScrollBar::backgroundColourId, hifi::base);
        viewport.setLookAndFeel(&theme); viewport.setViewedComponent(editor.get(), false);
        addAndMakeVisible(viewport); setSize(size.x, size.y);
        // MatrixIR alone switches between a fitted face and fixed-size detail.
        // Its return must refit even if the outer window changed meanwhile.
        if (dynamic_cast<MatrixIrEditor*>(editor.get())) editor->addComponentListener(this);
        juce::Desktop::getInstance().addFocusChangeListener(this);
    }
    ~NativeEditorViewport() override
    {
        juce::Desktop::getInstance().removeFocusChangeListener(this);
        editor->removeComponentListener(this);
        viewport.setViewedComponent(nullptr, false);
        editor->getAudioProcessor()->editorBeingDeleted(editor.get());
        editor.reset(); viewport.setLookAndFeel(nullptr);
    }
    void resized() override
    {
        if (layingOutEditor) return;
        const juce::ScopedValueSetter<bool> guard(layingOutEditor, true);
        viewport.setBounds(getLocalBounds());
        fitOwnedEditor(*editor, {getWidth(), getHeight()}, viewport.getScrollBarThickness());
    }
    void paint(juce::Graphics& g) override { g.fillAll(hifi::base); }
    // GUI-only opt-in: a vendor's isResizable flag is not this contract. Fixed
    // AURA faceplates also remain on their existing natural-size path.
    static juce::Point<int> minimumOwnedEditorSize(juce::Component& content)
    {
        juce::Point<int> minimum;
        if (dynamic_cast<LoudnessEditor*>(&content)) minimum = {724, 318};
        else if (dynamic_cast<ChannelAlignmentEditor*>(&content)) minimum = {704, 390};
        else if (dynamic_cast<SpectrumEditor*>(&content)) minimum = {680, 330};
        else if (dynamic_cast<BandLimitEditor*>(&content)) minimum = {740, 350};
        else if (dynamic_cast<IntuitiveEditor*>(&content)) minimum = {800, 350};
        else if (dynamic_cast<TransparentToneEditor*>(&content)) minimum = {900, 460};
        else if (dynamic_cast<CrossfeedEditor*>(&content)) minimum = {CrossfeedEditor::minimumWidth, CrossfeedEditor::minimumHeight};
        else if (auto* response = dynamic_cast<MatrixIrEditor*>(&content); response && response->supportsResponsiveLayout()) minimum = {880, 460};
        else if (dynamic_cast<ParametricEqEditor*>(&content)) minimum = {740, 360};
#if defined(AURA_DYNAMIC_EQ_EDITOR)
    else if (dynamic_cast<DynamicEqEditor*>(&content)) minimum = {740, 360};
#endif
        else if (auto* curve = dynamic_cast<GraphicEqEditor*>(&content); curve && curve->supportsResponsiveLayout()) minimum = {740, 360};
        else if (auto* builtin = dynamic_cast<BuiltinEditor*>(&content); builtin && builtin->supportsResponsiveBasicLayout()) minimum = {640, 270};
        else if (auto* builtin = dynamic_cast<BuiltinEditor*>(&content); builtin && builtin->supportsResponsiveOutputLayout()) minimum = {668, 364};
        else if (auto* builtin = dynamic_cast<BuiltinEditor*>(&content); builtin && builtin->supportsResponsiveColourLayout()) minimum = {760, 412};
        else if (auto* builtin = dynamic_cast<BuiltinEditor*>(&content); builtin && builtin->supportsResponsiveCompressorLayout()) minimum = {860, 418};
        else if (auto* builtin = dynamic_cast<BuiltinEditor*>(&content); builtin && builtin->supportsResponsiveSpectralLayout()) minimum = {920, 360};
        else if (dynamic_cast<juce::GenericAudioProcessorEditor*>(&content)) minimum = {480, 160};
        else if (dynamic_cast<Lv2ParameterEditor*>(&content)) minimum = {480, 256};
        return minimum;
    }
    static bool fitOwnedEditor(juce::Component& content, juce::Point<int> available, int scrollbarThickness,
                               juce::Point<int>* minimumSize = nullptr)
    {
        const auto minimum = minimumOwnedEditorSize(content);
        if (minimumSize) *minimumSize = minimum;
        if (minimum.isOrigin()) return false;
        const int bar = juce::jmax(0, scrollbarThickness);
        bool horizontal = false, vertical = false;
        for (int pass = 0; pass < 3; ++pass)
        {
            horizontal = minimum.x > available.x - (vertical ? bar : 0);
            vertical = minimum.y > available.y - (horizontal ? bar : 0);
        }
        const auto size = juce::Point<int>(juce::jmax(minimum.x, available.x - (vertical ? bar : 0)),
            juce::jmax(minimum.y, available.y - (horizontal ? bar : 0)));
        if (content.getWidth() != size.x || content.getHeight() != size.y) content.setSize(size.x, size.y);
        return true;
    }
    static juce::Point<int> fittedSize(juce::Point<int> natural, juce::Rectangle<int> available)
    {
        return {juce::jlimit(1, juce::jmax(1, available.getWidth() - 48), natural.x),
                juce::jlimit(1, juce::jmax(1, available.getHeight() - 96), natural.y)};
    }
    static bool install(juce::DocumentWindow& window, juce::AudioProcessorEditor* editor)
    {
        if (!dynamic_cast<BuiltinEditor*>(editor) && !dynamic_cast<ParametricEqEditor*>(editor) && !dynamic_cast<GraphicEqEditor*>(editor)
            && !dynamic_cast<SpectrumEditor*>(editor)
            && !dynamic_cast<CrossfeedEditor*>(editor) && !dynamic_cast<MatrixIrEditor*>(editor)
            && !dynamic_cast<IntuitiveEditor*>(editor) && !dynamic_cast<TransparentToneEditor*>(editor)
#if defined(AURA_DYNAMIC_EQ_EDITOR)
            && !dynamic_cast<DynamicEqEditor*>(editor)
#endif
            ) { window.setContentOwned(editor, true); return false; }
        auto* display = juce::Desktop::getInstance().getDisplays().getDisplayForPoint(juce::Desktop::getMousePosition().toFloat());
        const auto natural = juce::Point<int>(editor->getWidth(), editor->getHeight());
        window.setContentOwned(new NativeEditorViewport(editor, display ? fittedSize(natural, display->userBounds.toNearestInt()) : natural), true);
        return true;
    }
    static void placeWindow(juce::DocumentWindow& window)
    {
        if (auto* display = juce::Desktop::getInstance().getDisplays().getDisplayForPoint(juce::Desktop::getMousePosition().toFloat()))
        {
            const auto available = display->userBounds.toNearestInt();
            window.setBounds(window.getBounds().withCentre(available.getCentre()).constrainedWithin(available.reduced(8)));
        }
    }
    void reveal(juce::Component* component)
    {
        revealControl(viewport, *editor, component);
    }
    static bool pageVertically(juce::Viewport& viewport, const juce::KeyPress& key)
    {
        const auto code = key.getKeyCode();
        if (key.getModifiers().getRawFlags() != 0
            || (code != juce::KeyPress::pageUpKey && code != juce::KeyPress::pageDownKey)
            || !viewport.getVerticalScrollBar().isVisible() || viewport.getViewHeight() <= 0) return false;
        const int page = juce::jmax(1, viewport.getViewHeight() - 24);
        viewport.setViewPosition(viewport.getViewPosition().translated(0, code == juce::KeyPress::pageUpKey ? -page : page));
        return true;
    }
    // Logical content coordinates work for the built-in and embedded worker
    // viewports alike. Ignore focus on the whole editor or another machine.
    static void revealControl(juce::Viewport& viewport, juce::Component& content, juce::Component* component)
    {
        if (!component || component == &content || viewport.getViewedComponent() != &content
            || !content.isParentOf(component)) return;
        const auto target = content.getLocalArea(component, component->getLocalBounds());
        const auto visible = viewport.getViewArea(); auto position = visible.getPosition();
        if (target.getWidth() > visible.getWidth() || target.getX() < visible.getX()) position.x = target.getX();
        else if (target.getRight() > visible.getRight()) position.x = target.getRight() - visible.getWidth();
        if (target.getHeight() > visible.getHeight() || target.getY() < visible.getY()) position.y = target.getY();
        else if (target.getBottom() > visible.getBottom()) position.y = target.getBottom() - visible.getHeight();
        viewport.setViewPosition(position);
    }
    juce::Rectangle<int> visibleEditorArea() const { return viewport.getViewArea(); }
    juce::String screenshot(const juce::File& file)
    {
        file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()) return "Cannot create editor viewport screenshot.";
        juce::PNGImageFormat png;
        return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write editor viewport screenshot.";
    }
private:
    void componentMovedOrResized(juce::Component&, bool, bool sizeChanged) override
    { if (sizeChanged) resized(); }
    void globalFocusChanged(juce::Component* component) override
    {
        if (!juce::ModifierKeys::getCurrentModifiers().isAnyMouseButtonDown()) reveal(component);
    }
    hifi::LookAndFeel theme;
    std::unique_ptr<juce::AudioProcessorEditor> editor;
    PanelViewport viewport;
    bool layingOutEditor = false;
};
}
