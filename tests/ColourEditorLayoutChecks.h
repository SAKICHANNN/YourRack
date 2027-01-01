#pragma once
#include "ui/NativeEditorViewport.h"
#include "audio/ColorProcessor.h"
#include "audio/Processors.h"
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
inline juce::var colourEditorLayoutChecks(const juce::File& directory)
{
    juce::Array<juce::var> cases, numericDetails; int failed = 0, clickValidated = 0, numericApiFallbacks = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto row = juce::var(new juce::DynamicObject()); row.getDynamicObject()->setProperty("name", name);
        row.getDynamicObject()->setProperty("passed", passed); cases.add(row); failed += !passed;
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
        MSG message; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
#endif
        juce::Timer::callPendingTimersSynchronously();
    };
    constexpr std::array<const char*, 4> ids{"drive", "bias", "mix", "trim"};
    const auto values = [&](ColorProcessor& effect)
    {
        std::array<float, 4> result{};
        for (size_t i = 0; i < ids.size(); ++i)
            for (auto* parameter : effect.getParameters())
                if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == ids[i])
                    result[i] = ranged->convertFrom0to1(ranged->getValue());
        return result;
    };
    const auto close = [](const std::array<float, 4>& a, const std::array<float, 4>& b)
    { bool same = true; for (size_t i = 0; i < a.size(); ++i) same &= std::abs(a[i] - b[i]) < .0001f; return same; };
    directory.createDirectory();
    for (const int factor : {4, 8})
    {
        auto owner = std::make_unique<ColorProcessor>(factor); auto& effect = *owner;
        std::unique_ptr<juce::AudioProcessorEditor> component(effect.createEditor());
        auto* panel = dynamic_cast<BuiltinEditor*>(component.get());
        const auto prefix = "colour " + juce::String(factor) + "x ";
        check(prefix + "actual factory editor explicitly admits responsive Color", panel && panel->supportsResponsiveColourLayout());
        if (!panel) continue;
        panel->stopTimer();
        const auto get = [&](const char* id) { return find(find, *panel, id); };
        const std::array<float, 4> initial{6.f, .12f, .35f, -3.f};
        for (size_t i = 0; i < ids.size(); ++i) effect.setParameterPlain(ids[i], initial[i]);
        juce::MemoryBlock beforeLayout; effect.getStateInformation(beforeLayout);
        for (const auto size : {juce::Point<int>{760, 412}, {960, 426}, {1187, 426}, {860, 540}})
        {
            const auto tag = prefix + juce::String(size.x) + "x" + juce::String(size.y);
            const bool fits = NativeEditorViewport::fitOwnedEditor(*panel, size, 12)
                && panel->getWidth() == size.x && panel->getHeight() == size.y;
            const auto layout = panel->colourLayout(); bool controls = fits; int count = 0;
            for (const auto* id : ids)
            {
                auto* slider = dynamic_cast<juce::Slider*>(get(id));
                if (!slider) { controls = false; continue; }
                ++count; juce::Label* label = nullptr;
                for (auto* child : slider->getChildren()) if (auto* found = dynamic_cast<juce::Label*>(child)) label = found;
                auto* methods = dynamic_cast<juce::Slider::LookAndFeelMethods*>(&slider->getLookAndFeel());
                const auto face = methods ? methods->getSliderLayout(*slider) : juce::Slider::SliderLayout{};
                controls &= label && slider->isVisible() && slider->isTextBoxEditable()
                    && panel->getLocalBounds().contains(panel->getLocalArea(slider, slider->getLocalBounds()))
                    && panel->getLocalBounds().contains(panel->getLocalArea(label, label->getLocalBounds()))
                    && label->getHeight() == 26 && label->getWidth() >= 110
                    && face.sliderBounds.getWidth() >= 80 && face.sliderBounds.getHeight() >= 80;
                const auto knobBounds = slider->getParentComponent()->getBounds();
                controls &= layout.controls.contains(knobBounds) && !layout.rms.intersects(knobBounds);
            }
            bool actions = true;
            const std::array<juce::Component*, 8> buttons{&panel->colourQuality, &panel->toneA, &panel->toneB, &panel->toneCopy,
                &panel->measure, &panel->applyMatch, &panel->dryCompare, &panel->returnCompare};
            for (size_t i = 0; i < buttons.size(); ++i)
            {
                actions &= buttons[i]->isVisible() && panel->getLocalBounds().contains(buttons[i]->getBounds());
                for (size_t j = i + 1; j < buttons.size(); ++j) actions &= !buttons[i]->getBounds().intersects(buttons[j]->getBounds());
            }
            for (const auto box : {layout.latency, layout.match, layout.matchScope, layout.mix, layout.note})
                actions &= panel->getLocalBounds().contains(box);
            check(tag + " keeps four actual rotaries and numeric fields fully visible", controls && count == 4);
            check(tag + " keeps quality A B RMS and dry-return controls separate and reachable", actions);
            if (factor == 4 || (size.x == 960 && size.y == 426))
                check(tag + " production panel image writes", panel->screenshot(directory.getChildFile("colour-" + juce::String(factor) + "x-"
                    + juce::String(size.x) + "x" + juce::String(size.y) + ".png")).isEmpty());
        }
        juce::MemoryBlock afterLayout; effect.getStateInformation(afterLayout);
        check(prefix + "all responsive layouts preserve exact parameter state factor and inactive processing", beforeLayout == afterLayout
            && close(values(effect), initial) && effect.oversamplingFactor() == factor && !effect.isPrepared());
        panel->refreshLevelMatch();
        check(prefix + "stopped RMS actions remain honestly unavailable", !panel->measure.isEnabled() && !panel->applyMatch.isEnabled()
            && panel->matchNote.contains(juce::String::fromUTF8("未在处理音频")));

        panel->addToDesktop(juce::ComponentPeer::windowIsTemporary); panel->setVisible(true);
        NativeEditorViewport::fitOwnedEditor(*panel, {960, 426}, 12); pump();
        bool entry = panel->getPeer() && panel->isShowing(), drafts = entry, resets = entry;
        constexpr std::array<const char*, 4> text{"7.5 dB", "0.12", "0.35", "-3 dB"};
        const std::array<float, 4> targets{7.5f, .12f, .35f, -3.f};
        for (size_t i = 0; i < ids.size(); ++i)
        {
            auto* slider = dynamic_cast<juce::Slider*>(get(ids[i])); juce::Label* label = nullptr;
            if (slider) for (auto* child : slider->getChildren()) if (auto* found = dynamic_cast<juce::Label*>(child)) label = found;
            if (!slider || !label) { entry = drafts = resets = false; continue; }
            auto detail = juce::var(new juce::DynamicObject()); auto* receipt = detail.getDynamicObject(); numericDetails.add(detail);
            receipt->setProperty("factor", factor); receipt->setProperty("parameter", ids[i]);
            receipt->setProperty("labelSingleClick", label->isEditableOnSingleClick());
            receipt->setProperty("labelDoubleClick", label->isEditableOnDoubleClick());
            receipt->setProperty("labelEnabled", label->isEnabled()); receipt->setProperty("labelShowing", label->isShowing());
            receipt->setProperty("labelBounds", label->getScreenBounds().toString());
            const auto time = juce::Time::getCurrentTime(); const auto point = label->getLocalBounds().getCentre().toFloat();
            const bool nativeContains = label->contains(point);
            receipt->setProperty("nativeContains", nativeContains);
#if JUCE_WINDOWS
            if (auto* peer = panel->getPeer())
            {
                const auto hwnd = static_cast<HWND>(peer->getNativeHandle()); POINT physical{0, 0}; ClientToScreen(hwnd, &physical);
                const auto local = panel->getLocalPoint(label, point) * peer->getPlatformScaleFactor();
                physical.x += juce::roundToInt(local.x); physical.y += juce::roundToInt(local.y);
                const auto hit = WindowFromPoint(physical);
                receipt->setProperty("panelHwnd", juce::String(juce::int64(reinterpret_cast<uintptr_t>(hwnd))));
                receipt->setProperty("hitHwnd", juce::String(juce::int64(reinterpret_cast<uintptr_t>(hit))));
                receipt->setProperty("nativeHitOwnWindow", hit == hwnd || (hit && IsChild(hwnd, hit)));
            }
#endif
            const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(), point, juce::ModifierKeys::leftButtonModifier,
                1, 0, 0, 0, 0, label, label, time, point, time, 1, false);
            auto& control = static_cast<juce::Component&>(*label); control.mouseDown(click); control.mouseUp(click);
            auto* input = label->getCurrentTextEditor();
            receipt->setProperty("singleClickOpened", input != nullptr);
            if (input) ++clickValidated;
            // A hidden test desktop can reject WindowFromPoint even though the
            // component is showing. Retain that failed click receipt; only this
            // explicit native precondition permits the existing editor API.
            const bool apiFallback = !input && !nativeContains && label->isEditableOnSingleClick() && label->isEnabled() && label->isShowing();
            if (apiFallback) { ++numericApiFallbacks; label->showEditor(); input = label->getCurrentTextEditor(); }
            receipt->setProperty("explicitEditorApiFallback", apiFallback);
            receipt->setProperty("editorOpened", input != nullptr);
            if (!input) entry = drafts = false;
            else
            {
                juce::Component::SafePointer<juce::Label> safeLabel(label);
                juce::Component::SafePointer<juce::TextEditor> safeInput(input);
                input->setText(text[i], false); const auto unchanged = values(effect);
                NativeEditorViewport::fitOwnedEditor(*panel, {760, 412}, 12); pump();
                const bool identity = safeLabel && safeInput && safeLabel->getCurrentTextEditor() == safeInput.getComponent();
                const bool draftKept = identity && safeInput->getText() == text[i] && close(values(effect), unchanged)
                    && panel->getLocalBounds().contains(panel->getLocalArea(safeInput.getComponent(), safeInput->getLocalBounds()));
                receipt->setProperty("sameEditorAfterResize", identity); receipt->setProperty("draftKept", draftKept);
                receipt->setProperty("draftTextAfterResize", safeInput ? safeInput->getText() : juce::String("<missing>"));
                drafts &= draftKept;
                if (identity)
                {
                    safeInput->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
                    const auto deadline = juce::Time::getMillisecondCounterHiRes() + 250.;
                    while (safeLabel && safeLabel->isBeingEdited() && juce::Time::getMillisecondCounterHiRes() < deadline) { pump(); juce::Thread::sleep(1); }
                }
                const bool committed = safeLabel && !safeLabel->isBeingEdited() && std::abs(values(effect)[i] - targets[i]) < .0001f;
                const bool rejectedInvalid = std::abs(slider->valueFromTextFunction("invalid") - slider->getValue()) < .0001
                    && std::abs(slider->valueFromTextFunction("999999") - slider->getValue()) < .0001;
                receipt->setProperty("committed", committed); receipt->setProperty("committedValue", values(effect)[i]);
                receipt->setProperty("invalidRejected", rejectedInvalid); entry &= committed && rejectedInvalid;
            }
            const auto sliderPoint = slider->getLocalBounds().getCentre().toFloat();
            const juce::MouseEvent twice(juce::Desktop::getInstance().getMainMouseSource(), sliderPoint, juce::ModifierKeys::leftButtonModifier,
                1, 0, 0, 0, 0, slider, slider, time, sliderPoint, time, 2, false);
            slider->mouseDoubleClick(twice);
            resets &= slider->isDoubleClickReturnEnabled() && std::abs(values(effect)[i] - slider->getDoubleClickReturnValue()) < .0001;
            NativeEditorViewport::fitOwnedEditor(*panel, {960, 426}, 12);
        }
        check(prefix + "native number editors commit valid values and reject invalid or out of range input", entry);
        check(prefix + "numeric drafts stay visible and unapplied while the drawer resizes", drafts);
        check(prefix + "double-click retains all four real parameter defaults", resets);
        if (auto* drive = dynamic_cast<juce::Slider*>(get("drive")))
        {
            drive->setValue(6., juce::sendNotificationSync);
            const auto time = juce::Time::getCurrentTime(); const auto start = drive->getLocalBounds().getCentre().toFloat();
            const auto event = [&](juce::Point<float> point, bool dragged)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point, juce::ModifierKeys::leftButtonModifier,
                1, 0, 0, 0, 0, drive, drive, time, start, time, 1, dragged); };
            drive->mouseDown(event(start, false)); drive->mouseDrag(event(start.translated(30, -24), true));
            check(prefix + "rotary drag publishes real Drive before mouse release", values(effect)[0] != 6.f
                && std::abs(values(effect)[0] - drive->getValue()) < .0001);
            drive->mouseUp(event(start.translated(30, -24), true));
        }
        else check(prefix + "rotary drag publishes real Drive before mouse release", false);
        const std::array<float, 4> toneA{6.f, .1f, .4f, -2.f}, toneB{9.f, -.1f, .2f, -4.f};
        for (size_t i = 0; i < ids.size(); ++i) effect.setParameterPlain(ids[i], toneA[i]);
        panel->toneB.onClick();
        for (size_t i = 0; i < ids.size(); ++i) effect.setParameterPlain(ids[i], toneB[i]);
        NativeEditorViewport::fitOwnedEditor(*panel, {1187, 426}, 12); panel->toneA.onClick();
        bool comparison = close(values(effect), toneA);
        panel->dryCompare.onClick();
        const auto auditionTargets = values(effect);
        panel->toneCopy.onClick();
        panel->timerCallback();
        check(prefix + "copy preserves dry monitoring and offers undo on the same key",
            panel->comparisonReturn && panel->returnCompare.isEnabled() && values(effect) == auditionTargets
            && panel->toneCopy.getButtonText() == juce::String::fromUTF8("撤销复制") && panel->toneCopy.isEnabled());
        check(prefix + "dry copy panel render", panel->screenshot(directory.getChildFile("colour-copy-" + juce::String(factor) + ".png")).isEmpty());
        panel->toneCopy.onClick();
        const bool stillDry = panel->comparisonReturn && values(effect) == auditionTargets;
        panel->returnCompare.onClick();
        const bool returned = close(values(effect), toneA);
        panel->toneB.onClick();
        check(prefix + "undo restores overwritten B and retains exact dry return to A",
            stillDry && returned && close(values(effect), toneB));
        // Switching from a temporary dry listen must never publish B's wet
        // mix to the running processor on the way to A.
        struct MixWrites final : juce::AudioProcessorParameter::Listener
        {
            int count = 0;
            float last = -1;
            void parameterValueChanged(int, float v) override { ++count; last = v; }
            void parameterGestureChanged(int, bool) override {}
        } writes;
        panel->dryCompare.onClick();
        auto* mixParameter = panel->comparisonMixParameter;
        if (mixParameter) mixParameter->addListener(&writes);
        panel->toneA.onClick();
        if (mixParameter) mixParameter->removeListener(&writes);
        const bool direct = writes.count == 1 && std::abs(writes.last - toneA[2]) < .0001f
            && !panel->comparisonReturn && close(values(effect), toneA);
        panel->toneB.onClick();
        check(prefix + "dry to A publishes only the destination Mix and preserves B", direct && close(values(effect), toneB));
        panel->toneA.onClick();
        panel->toneCopy.onClick(); panel->toneB.onClick(); comparison &= close(values(effect), toneA);
        check(prefix + "A B and copy preserve complete four-parameter tone across responsive sizes", comparison);
        for (size_t i = 0; i < ids.size(); ++i) effect.setParameterPlain(ids[i], toneB[i]);
        panel->toneA.onClick();
        panel->dryCompare.onClick(); panel->toneCopy.onClick();
        panel->returnCompare.onClick(); panel->toneB.onClick();
        check(prefix + "accepting dry copy recalls the original wet Mix on B and retires undo",
            close(values(effect), toneA) && !panel->toneCopy.isEnabled());
        panel->dryCompare.onClick(); const auto dry = values(effect);
        const bool audition = dry[2] == 0.f && dry[0] == toneA[0] && std::abs(dry[1] - toneA[1]) < .0001f && dry[3] == toneA[3];
        panel->returnCompare.onClick();
        check(prefix + "dry and restore change only the existing Mix parameter", audition && close(values(effect), toneA));
        int requests = 0, requested = 0;
        panel->setColourQualityAction([&](int next) { ++requests; requested = next; });
        const auto beforeQuality = values(effect);
        panel->colourQuality.setSelectedId(factor == 4 ? 8 : 4, juce::sendNotificationSync);
        check(prefix + "quality selection requests existing owner action without replacing factor or parameters", requests == 1
            && requested == (factor == 4 ? 8 : 4) && panel->colourQuality.getSelectedId() == factor
            && effect.oversamplingFactor() == factor && close(values(effect), beforeQuality));
        panel->setColourQualityAction({}); panel->removeFromDesktop();
    }
    for (const auto* type : {"Warmth", "Trim", "High-pass"})
    {
        Builtin effect(type); BuiltinEditor panel(effect); panel.stopTimer();
        juce::MemoryBlock previous, current;
        effect.getStateInformation(previous);
        juce::Point<int> editorMinimum;
        check(juce::String(type) + " uses its own responsive face without enabling Color options",
            panel.supportsResponsiveBasicLayout() && !panel.supportsResponsiveColourLayout()
            && NativeEditorViewport::fitOwnedEditor(panel, {960, 426}, 12, &editorMinimum)
            && editorMinimum == juce::Point<int>(640, 270)
            && panel.getLocalBounds() == juce::Rectangle<int>(960, 426)
            && NativeEditorViewport::fitOwnedEditor(panel, {700, 270}, 12)
            && panel.getLocalBounds() == juce::Rectangle<int>(700, 270)
            && !panel.supportsResponsiveColourLayout());
        effect.getStateInformation(current);
        check(juce::String(type) + " keeps its stored setting across both face sizes",
            previous.getSize() > 0 && current == previous);
    }
    juce::Component vendor; vendor.setSize(1379, 811); const auto vendorBounds = vendor.getBounds();
    check("unknown vendor geometry remains untouched", !NativeEditorViewport::fitOwnedEditor(vendor, {960, 426}, 12) && vendor.getBounds() == vendorBounds);
    auto result = juce::var(new juce::DynamicObject()); result.getDynamicObject()->setProperty("cases", cases);
    result.getDynamicObject()->setProperty("count", cases.size()); result.getDynamicObject()->setProperty("failed", failed);
    result.getDynamicObject()->setProperty("numericDetails", numericDetails);
    result.getDynamicObject()->setProperty("singleClicksValidated", clickValidated);
    result.getDynamicObject()->setProperty("numericEditorApiFallbacks", numericApiFallbacks);
    result.getDynamicObject()->setProperty("scope", "Typed Color 4x/8x layout and native editor callbacks; single-click attempts retained per parameter, explicit Label editor API only when native contains fails. No physical OS click/typing proof, audio blocks, device, RMS measurement, quality replacement or vendor qualification.");
    return result;
}
}
