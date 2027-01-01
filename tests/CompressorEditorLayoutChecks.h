#pragma once
#include "ui/NativeEditorViewport.h"
#include "audio/CompressorProcessor.h"
#include "audio/ColorProcessor.h"
#include "audio/IntuitiveProcessor.h"
#include "audio/PeakLimiterProcessor.h"
#include "audio/SpectralProcessor.h"
#include <cmath>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#pragma push_macro("small")
#include <windows.h>
#pragma pop_macro("small")
#endif

namespace aura
{
inline juce::var compressorEditorLayoutChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks, controls; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    const auto find = [](auto&& self, juce::Component& root, const juce::String& id) -> juce::Component*
    {
        if (root.getComponentID() == id) return &root;
        for (auto* child : root.getChildren()) if (auto* found = self(self, *child, id)) return found;
        return nullptr;
    };
    const auto pump = []
    {
#if JUCE_WINDOWS
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
#endif
        juce::Timer::callPendingTimersSynchronously();
    };
    constexpr std::array<const char*, 8> ids{"thresholdDb", "ratio", "attackMs", "releaseMs", "kneeDb", "makeupDb", "mix", "detectorHighpassHz"};
    constexpr std::array<const char*, 8> captions{"阈值", "比例", "起音", "释放", "软拐点", "手动补偿", "干湿比例", "检测高通"};
    constexpr std::array<const char*, 8> texts{"-24 dB", "4", "20 ms", "250 ms", "12 dB", "3 dB", "0.5", "120 Hz"};
    constexpr std::array<float, 8> targets{-24, 4, 20, 250, 12, 3, .5f, 120};
    CompressorProcessor effect;
    std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());
    auto* panel = dynamic_cast<BuiltinEditor*>(editor.get());
    check("actual compressor factory explicitly opts into the compact owned layout", panel && effect.getParameters().size() == 8
        && panel->supportsResponsiveCompressorLayout() && !panel->supportsResponsiveColourLayout()
        && panel->getWidth() == 860 && panel->getHeight() == 418);
    if (!panel)
    {
        auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
        return juce::var(result);
    }
    panel->stopTimer();
    const auto sliderFor = [&](size_t i) { return dynamic_cast<juce::Slider*>(find(find, *panel, ids[i])); };
    const auto plain = [&](size_t i)
    {
        auto* parameter = dynamic_cast<juce::RangedAudioParameter*>(effect.getParameters()[int(i)]);
        return parameter ? parameter->convertFrom0to1(parameter->getValue()) : 0.f;
    };
    for (size_t i = 0; i < ids.size(); ++i) effect.setParameterPlain(ids[i], targets[i]);
    juce::MemoryBlock before; effect.getStateInformation(before); directory.createDirectory();
    bool rendered = true;
    for (const auto size : {juce::Point<int>{860, 418}, {960, 426}, {1187, 426}, {1040, 540}})
    {
        bool complete = NativeEditorViewport::fitOwnedEditor(*panel, size, 12)
            && panel->getWidth() == size.x && panel->getHeight() == size.y;
        const auto layout = panel->compressorLayout();
        for (size_t i = 0; i < ids.size(); ++i)
        {
            auto* slider = sliderFor(i); juce::Label* label = nullptr;
            if (slider) for (auto* child : slider->getChildren()) if (auto* found = dynamic_cast<juce::Label*>(child)) label = found;
            auto* methods = slider ? dynamic_cast<juce::Slider::LookAndFeelMethods*>(&slider->getLookAndFeel()) : nullptr;
            const auto face = methods ? methods->getSliderLayout(*slider) : juce::Slider::SliderLayout{};
            complete &= slider && label && slider->isVisible() && slider->isTextBoxEditable()
                && slider->getTitle().contains(juce::String::fromUTF8(captions[i])) && label->getWidth() == 118 && label->getHeight() == 26
                && face.sliderBounds.getWidth() >= 107 && face.sliderBounds.getHeight() >= 107;
            if (!slider || !label) continue;
            const auto knob = slider->getParentComponent()->getBounds();
            complete &= knob == layout.controls[i] && knob.getWidth() >= 134 && knob.getHeight() == 166
                && panel->getLocalBounds().contains(panel->getLocalArea(label, label->getLocalBounds()))
                && !knob.intersects(layout.plot) && !knob.intersects(layout.reduction) && !knob.intersects(layout.note)
                && !knob.intersects(layout.title);
            for (size_t j = i + 1; j < ids.size(); ++j) complete &= !knob.intersects(layout.controls[j]);
        }
        complete &= panel->getLocalBounds().contains(layout.reduction) && panel->getLocalBounds().contains(layout.plot)
            && layout.plot.toFloat().contains(layout.transfer) && layout.transfer.getWidth() >= 202 && layout.transfer.getHeight() >= 158
            && layout.plot.contains(layout.plotTitle) && layout.plot.contains(layout.plotScope)
            && !layout.plotScope.toFloat().intersects(layout.transfer) && !layout.plotTitle.toFloat().intersects(layout.transfer)
            && !panel->dryCompare.isVisible() && !panel->returnCompare.isVisible() && !panel->toneA.isVisible();
        check("all eight real controls numbers GR and curve fit " + juce::String(size.x) + "x" + juce::String(size.y), complete);
        rendered &= panel->screenshot(directory.getChildFile("compressor-" + juce::String(size.x) + "x" + juce::String(size.y) + ".png")).isEmpty();
    }
    juce::MemoryBlock after; effect.getStateInformation(after);
    check("four layouts preserve exact eight-parameter processor state without preparing audio", before == after && !effect.isPrepared()
        && !effect.hasOutputObservation() && effect.getLatencySamples() == 0 && panel->compressorReductionText() == juce::String::fromUTF8("未运行"));
    check("four compact production renders write", rendered);
    panel->addToDesktop(juce::ComponentPeer::windowIsTemporary); panel->setVisible(true);
    NativeEditorViewport::fitOwnedEditor(*panel, {960, 426}, 12); pump();
    bool entries = panel->getPeer() && panel->isShowing(), drafts = entries, defaults = entries, live = entries;
    for (size_t i = 0; i < ids.size(); ++i)
    {
        auto* slider = sliderFor(i); juce::Label* label = nullptr;
        if (slider) for (auto* child : slider->getChildren()) if (auto* found = dynamic_cast<juce::Label*>(child)) label = found;
        if (!slider || !label) { entries = drafts = defaults = live = false; continue; }
        auto* data = new juce::DynamicObject(); data->setProperty("parameter", ids[i]); controls.add(juce::var(data));
        // The typed target must differ from the current value: retaining the
        // editor alone would not prove that resize left the draft unapplied.
        slider->setValue(slider->getDoubleClickReturnValue(), juce::sendNotificationSync); pump();
        label->showEditor(); auto* text = label->getCurrentTextEditor();
        const auto old = plain(i);
        if (text)
        {
            juce::Component::SafePointer<juce::Label> safeLabel(label);
            juce::Component::SafePointer<juce::TextEditor> safeText(text);
            text->setText(texts[i], false); NativeEditorViewport::fitOwnedEditor(*panel, {860, 418}, 12); pump();
            const bool kept = safeLabel && safeText && safeLabel->getCurrentTextEditor() == safeText.getComponent()
                && safeText->getText() == texts[i] && plain(i) == old
                && panel->getLocalBounds().contains(panel->getLocalArea(safeText.getComponent(), safeText->getLocalBounds()));
            drafts &= kept; data->setProperty("draftRetained", kept);
            if (safeText) safeText->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
            const auto until = juce::Time::getMillisecondCounterHiRes() + 200.;
            while (safeLabel && safeLabel->isBeingEdited() && juce::Time::getMillisecondCounterHiRes() < until) { pump(); juce::Thread::sleep(1); }
            const bool committed = safeLabel && !safeLabel->isBeingEdited() && std::abs(plain(i) - targets[i]) < .001f;
            const bool invalid = slider->valueFromTextFunction && std::abs(slider->valueFromTextFunction("invalid") - plain(i)) < .001
                && std::abs(slider->valueFromTextFunction("999999") - plain(i)) < .001;
            entries &= committed && invalid; data->setProperty("committed", committed); data->setProperty("invalidRetained", invalid);
        }
        else { entries = drafts = false; data->setProperty("editorOpened", false); }
        const auto time = juce::Time::getCurrentTime(); const juce::Point<float> point{float(slider->getWidth()) / 2.f, 52.f};
        const auto event = [&](juce::Point<float> at, bool dragged, int clicks = 1)
        { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), at, juce::ModifierKeys::leftButtonModifier,
            1, 0, 0, 0, 0, slider, slider, time, point, time, clicks, dragged); };
        slider->mouseDoubleClick(event(point, false, 2));
        const bool reset = slider->isDoubleClickReturnEnabled() && std::abs(plain(i) - slider->getDoubleClickReturnValue()) < .001;
        defaults &= reset; data->setProperty("defaultRestored", reset);
        const auto initial = plain(i); const auto drag = point.translated(0, slider->getValue() == slider->getMaximum() ? 28.f : -28.f);
        slider->mouseDown(event(point, false)); slider->mouseDrag(event(drag, true));
        const bool updated = plain(i) != initial && std::abs(plain(i) - slider->getValue()) < .001;
        live &= updated; data->setProperty("liveBeforeRelease", updated); slider->mouseUp(event(drag, true));
        NativeEditorViewport::fitOwnedEditor(*panel, {960, 426}, 12);
    }
    check("all eight attached numeric editors commit units and retain invalid values", entries);
    check("all eight numeric drafts survive drawer resize without applying", drafts);
    check("all eight double-click callbacks restore their original parameter defaults", defaults);
    check("all eight rotary drag callbacks publish before mouse release", live);
    auto* detector = sliderFor(7);
    check("detector OFF and Hz parser retain their existing range and meaning", detector && detector->valueFromTextFunction
        && detector->valueFromTextFunction("OFF") == 0 && detector->valueFromTextFunction("1 Hz") == 1
        && detector->valueFromTextFunction("300 Hz") == 300 && detector->valueFromTextFunction("1kHz") == detector->getValue());
    auto* makeup = sliderFor(5);
    check("makeup retains its colored output-peak ring and the compressor remains device-free", makeup
        && bool(makeup->getProperties()["auraSignalMeter"]) && !effect.isPrepared() && !effect.hasOutputObservation());
    panel->removeFromDesktop();
    {
        juce::Viewport viewport; viewport.setScrollBarsShown(true, true); viewport.setScrollBarThickness(12);
        viewport.setBounds(0, 0, 1187, 426); viewport.setViewedComponent(panel, false);
        NativeEditorViewport::fitOwnedEditor(*panel, {1187, 426}, 12);
        const bool ordinary = !viewport.getHorizontalScrollBar().isVisible() && !viewport.getVerticalScrollBar().isVisible();
        viewport.setBounds(0, 0, 830, 400); NativeEditorViewport::fitOwnedEditor(*panel, {830, 400}, 12);
        check("ordinary drawer needs no scrollbars and smaller drawers retain native access at the minimum", ordinary
            && panel->getWidth() >= 860 && panel->getHeight() >= 418
            && viewport.getHorizontalScrollBar().isVisible() && viewport.getVerticalScrollBar().isVisible());
        viewport.setViewedComponent(nullptr, false);
    }
    for (auto mode : {SpectralProcessor::AnalysisMode::standard, SpectralProcessor::AnalysisMode::bassLong})
    {
        SpectralProcessor spectral(mode); BuiltinEditor separate(spectral); separate.stopTimer();
        check("Spectral has its separate typed layout outside Compressor opt-in", !separate.supportsResponsiveCompressorLayout()
            && separate.supportsResponsiveSpectralLayout() && NativeEditorViewport::fitOwnedEditor(separate, {1187, 426}, 12)
            && separate.getWidth() == 1187 && separate.getHeight() == 426);
    }
    PeakLimiterProcessor limiter; BuiltinEditor outputPanel(limiter); outputPanel.stopTimer();
    Builtin warmth("Warmth"); BuiltinEditor fixedWarmth(warmth); fixedWarmth.stopTimer(); const auto warmthBounds = fixedWarmth.getBounds();
    juce::Component vendor; vendor.setSize(1379, 811); const auto vendorBounds = vendor.getBounds();
    check("limiter fits the dedicated output panel layout independently of Compressor",
        outputPanel.supportsResponsiveOutputLayout() && !outputPanel.supportsResponsiveCompressorLayout()
        && NativeEditorViewport::fitOwnedEditor(outputPanel, {1187, 426}, 12)
        && outputPanel.getWidth() == 1187 && outputPanel.getHeight() == 426);
    check("simple Warmth and vendor geometry stay fixed",
        !NativeEditorViewport::fitOwnedEditor(fixedWarmth, {1187, 426}, 12)
        && fixedWarmth.getBounds() == warmthBounds && !NativeEditorViewport::fitOwnedEditor(vendor, {1187, 426}, 12) && vendor.getBounds() == vendorBounds);
    ColorProcessor colour; BuiltinEditor colourPanel(colour); colourPanel.stopTimer();
    IntuitiveProcessor intuitive; std::unique_ptr<juce::AudioProcessorEditor> intuitivePanel(intuitive.createEditor());
    check("existing typed Color and Intuitive responsive paths remain admitted", colourPanel.supportsResponsiveColourLayout()
        && !colourPanel.supportsResponsiveCompressorLayout() && NativeEditorViewport::fitOwnedEditor(colourPanel, {960, 426}, 12)
        && colourPanel.getWidth() == 960 && colourPanel.getHeight() == 426 && intuitivePanel
        && NativeEditorViewport::fitOwnedEditor(*intuitivePanel, {960, 426}, 12) && intuitivePanel->getHeight() == 426);
    auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("controlDetails", controls);
    result->setProperty("scope", "Production typed editor and viewport geometry, attached parameter/text/drag/reset callbacks and software renders. Explicit Label editor API and component key delivery; no physical OS typing/click, audio blocks, real GR measurement, hardware or input-latency proof. Original transfer formula is preserved, not requalified here.");
    return juce::var(result);
}
}
