#pragma once
#include "ui/NativeEditorViewport.h"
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
// Isolated GUI fixture: production controls and sizing policy, no stream/device.
inline juce::var drawerEditorLayoutChecks(const juce::File& directory)
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto row = juce::var(new juce::DynamicObject());
        row.getDynamicObject()->setProperty("name", name); row.getDynamicObject()->setProperty("passed", passed);
        cases.add(row); failed += !passed;
    };
    const auto find = [](auto&& self, juce::Component& root, const juce::String& id) -> juce::Component*
    {
        if (root.getComponentID() == id) return &root;
        for (auto* child : root.getChildren()) if (auto* result = self(self, *child, id)) return result;
        return nullptr;
    };
    const auto valueLabel = [](juce::Slider& slider) -> juce::Label*
    {
        for (auto* child : slider.getChildren()) if (auto* label = dynamic_cast<juce::Label*>(child)) return label;
        return nullptr;
    };
    const auto pump = []
    {
#if JUCE_WINDOWS
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
#endif
        juce::Timer::callPendingTimersSynchronously();
    };
    auto processor = std::make_unique<IntuitiveProcessor>(); auto& effect = *processor;
    IntuitiveEditor panel(effect);
    const auto get = [&](const juce::String& id) { return find(find, panel, id); };
    const auto& descriptors = IntuitiveKernel::descriptors();
    panel.setSize(980, 480);
    const auto dailyKey = [&](const char* id, bool visible)
    {
        auto* key = get(id);
        return key && key->isVisible() == visible;
    };
    check("a neutral listening surface has search, the listening key and a single comparison entry",
        dailyKey("voicingSearch", true) && dailyKey("voicingBrowse", true) && dailyKey("voicingComparisonTools", true)
        && dailyKey("voicingNeutral", false) && dailyKey("voicingReview", false) && dailyKey("voicingResults", false)
        && dailyKey("voicingDifferences", false) && dailyKey("voicingCompareCopy", false)
        && dailyKey("voicingCompareA", false) && dailyKey("voicingCompareB", false)
        && panel.screenshot(directory.getChildFile("intuitive-first.png")).isEmpty());
    for (size_t i = 0; i < descriptors.size(); ++i) effect.setParameterPlain(descriptors[i].id, float(int(i % 7) - 3) * .1f);
    juce::MemoryBlock beforeLayout; effect.getStateInformation(beforeLayout);
    double shortestTravel = 1.e9;
    directory.createDirectory();
    for (const auto size : {juce::Point<int>{800, 350}, {960, 360}, {960, 426}, {960, 672}})
    {
        const auto tag = juce::String(size.x) + "x" + juce::String(size.y);
        check(tag + " owned editor fits exact available bounds without an outer scrollbar", NativeEditorViewport::fitOwnedEditor(panel, size, 12)
            && panel.getWidth() == size.x && panel.getHeight() == size.y);
        for (int bank = 0; bank < 6; ++bank)
        {
            panel.showBank(bank); int visible = 0; bool contained = true, separated = true;
            for (const auto& descriptor : descriptors)
            {
                auto* slider = dynamic_cast<juce::Slider*>(get(descriptor.id));
                if (!slider) { contained = false; continue; }
                if (!slider->isVisible() || !slider->getParentComponent()->isVisible()) continue;
                ++visible;
                auto* label = valueLabel(*slider);
                auto* methods = dynamic_cast<juce::Slider::LookAndFeelMethods*>(&slider->getLookAndFeel());
                const auto geometry = methods ? methods->getSliderLayout(*slider) : juce::Slider::SliderLayout{};
                const auto bounds = panel.getLocalArea(slider, slider->getLocalBounds());
                contained &= label && panel.getLocalBounds().contains(bounds)
                    && panel.getLocalBounds().contains(panel.getLocalArea(label, label->getLocalBounds()))
                    && label->getHeight() >= 26 && label->getWidth() >= 80 && slider->isTextBoxEditable()
                    && descriptor.bank == bank && slider->getSliderStyle() == juce::Slider::LinearVertical;
                separated &= geometry.textBoxBounds.getY() >= geometry.sliderBounds.getBottom();
                const auto travel = std::abs(slider->getPositionOfValue(1.) - slider->getPositionOfValue(-1.));
                shortestTravel = juce::jmin(shortestTravel, double(travel));
                contained &= travel >= 120.f;
                for (auto* child : panel.getChildren())
                    if (child->isVisible() && (dynamic_cast<juce::Button*>(child) || dynamic_cast<juce::TextEditor*>(child) || dynamic_cast<juce::ComboBox*>(child)))
                        separated &= !child->getBounds().intersects(bounds) && panel.getLocalBounds().contains(child->getBounds());
            }
            check(tag + " bank" + juce::String(bank) + " keeps eight real faders numeric fields and full travel visible", visible == 8 && contained && separated);
        }
        panel.showBank(0);
        check(tag + " production editor snapshot writes", panel.screenshot(directory.getChildFile("intuitive-" + tag + ".png")).isEmpty());
    }
    // Sweep both the tight spacing and the second-line legend transitions.
    // A larger window must never make an existing fader less precise.
    bool smoothTravel = true;
    float previousTravel = 0.f;
    auto* firstFader = dynamic_cast<juce::Slider*>(get(descriptors.front().id));
    for (int height = 350; height <= 421; ++height)
    {
        if (!firstFader || !NativeEditorViewport::fitOwnedEditor(panel, {800, height}, 12))
        { smoothTravel = false; break; }
        const auto travel = std::abs(firstFader->getPositionOfValue(1.) - firstFader->getPositionOfValue(-1.));
        smoothTravel &= panel.getHeight() == height && travel >= 120.f && travel >= previousTravel
            && (previousTravel == 0.f || travel - previousTravel <= 1.f);
        previousTravel = travel;
    }
    check("intuitive faders grow continuously through short drawers and bilingual legends", smoothTravel);
    juce::MemoryBlock afterLayout; effect.getStateInformation(afterLayout);
    check("resizing and visiting all six banks preserve exact 48-parameter and A/B state bytes", beforeLayout == afterLayout);
    auto* status = dynamic_cast<juce::Label*>(get("voicingState"));
    check("unprepared editor truthfully offers editing without claiming fault or saved state", status && !effect.isPrepared() && !effect.processingFailed()
        && status->getText().contains(juce::String::fromUTF8("未开始处理")) && !status->getText().contains(juce::String::fromUTF8("已保存")));

    // Numeric entry needs a real peer for Label's contains() path. This peer
    // belongs only to the isolated test process; OS input is still not injected.
    panel.addToDesktop(juce::ComponentPeer::windowIsTemporary); panel.setVisible(true);
    NativeEditorViewport::fitOwnedEditor(panel, {800, 350}, 12); pump();
    int reachable = 0;
    for (const auto& descriptor : descriptors)
    {
        if (descriptor.bank != 0) continue;
        auto* slider = dynamic_cast<juce::Slider*>(get(descriptor.id));
        if (auto* label = slider ? valueLabel(*slider) : nullptr)
        {
            const auto field = panel.getLocalArea(label, label->getLocalBounds());
            if (panel.getComponentAt(field.getCentre()) == label) ++reachable;
        }
    }
    check("all eight percentage displays receive clicks in the smallest drawer", reachable == 8);
    NativeEditorViewport::fitOwnedEditor(panel, {960, 426}, 12); pump();
    check("numeric callback checks own a native peer", panel.getPeer() && panel.isShowing());
    for (int bank = 0; bank < 6; ++bank)
    {
        panel.showBank(bank); bool entry = true, reset = true, draft = true;
        for (size_t i = 0; i < descriptors.size(); ++i)
        {
            if (descriptors[i].bank != bank) continue;
            auto* slider = dynamic_cast<juce::Slider*>(get(descriptors[i].id));
            auto* label = slider ? valueLabel(*slider) : nullptr;
            if (!slider || !label) { entry = reset = draft = false; continue; }
            const auto time = juce::Time::getCurrentTime();
            const auto point = label->getLocalBounds().getCentre().toFloat();
            const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(), point,
                juce::ModifierKeys::leftButtonModifier, 1, 0, 0, 0, 0, label, label, time, point, time, 1, false);
            label->mouseDown(click); static_cast<juce::Component*>(label)->mouseUp(click);
            auto* input = label->getCurrentTextEditor();
            if (!input) { entry = draft = false; continue; }
            input->setText("-42.5%", false);
            const auto unchanged = effect.settings();
            NativeEditorViewport::fitOwnedEditor(panel, {960, 360}, 12); pump();
            draft &= label->getCurrentTextEditor() == input && input->getText() == "-42.5%" && effect.settings() == unchanged
                && panel.getLocalBounds().contains(panel.getLocalArea(input, input->getLocalBounds()));
            input->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
            const auto deadline = juce::Time::getMillisecondCounterHiRes() + 250.;
            while (label->isBeingEdited() && juce::Time::getMillisecondCounterHiRes() < deadline) { pump(); juce::Thread::sleep(1); }
            entry &= !label->isBeingEdited() && std::abs(slider->getValue() + .425) < .0011 && std::abs(effect.settings()[i] + .425f) < .0011;
            entry &= std::abs(slider->valueFromTextFunction("invalid") - slider->getValue()) < .0001
                && std::abs(slider->valueFromTextFunction("101%") - slider->getValue()) < .0001;
            const auto sliderPoint = slider->getLocalBounds().getCentre().toFloat();
            const juce::MouseEvent doubleClick(juce::Desktop::getInstance().getMainMouseSource(), sliderPoint,
                juce::ModifierKeys::leftButtonModifier, 1, 0, 0, 0, 0, slider, slider, time, sliderPoint, time, 2, false);
            slider->mouseDoubleClick(doubleClick);
            reset &= slider->isDoubleClickReturnEnabled() && effect.settings()[i] == 0;
            NativeEditorViewport::fitOwnedEditor(panel, {960, 426}, 12);
        }
        check("bank" + juce::String(bank) + " single-click numeric Return and invalid input keep real parameter contract", entry);
        check("bank" + juce::String(bank) + " typed drafts survive responsive resizing without applying", draft);
        check("bank" + juce::String(bank) + " actual double-click still resets all eight parameters", reset);
    }
    auto* search = dynamic_cast<juce::TextEditor*>(get("voicingSearch")); bool searchable = search != nullptr;
    for (const auto& term : {juce::String::fromUTF8("温暖"), juce::String("HEIGHT"), juce::String("PRaT")})
        if (search)
        {
            search->setText(term, false); if (search->onTextChange) search->onTextChange(); if (search->onReturnKey) search->onReturnKey();
            searchable &= panel.selectedBank() == (term == "HEIGHT" ? 3 : term == "PRaT" ? 5 : 0);
        }
    if (search) { search->setText({}, false); if (search->onTextChange) search->onTextChange(); }
    check("compact bilingual search keeps all existing bank navigation", searchable);
    const auto clickButton = [&](const char* id)
    {
        auto* button = dynamic_cast<juce::TextButton*>(get(id));
        if (!button || !button->onClick) return false;
        button->onClick(); return true;
    };
    IntuitiveProcessor::Settings bankA{}, bankB{};
    for (size_t i = 0; i < bankA.size(); ++i)
    {
        bankA[i] = float(i % 4) * .1f; bankB[i] = -.5f;
    }
    bankA = IntuitiveKernel::canonical(bankA); bankB = IntuitiveKernel::canonical(bankB);
    for (size_t i = 0; i < bankA.size(); ++i) effect.setParameterPlain(descriptors[i].id, bankA[i]);
    bool comparison = clickButton("voicingComparisonTools") && clickButton("voicingCompareB");
    for (size_t i = 0; i < bankB.size(); ++i) effect.setParameterPlain(descriptors[i].id, bankB[i]);
    comparison &= clickButton("voicingCompareA") && effect.settings() == bankA;
    comparison &= clickButton("voicingCompareCopy") && clickButton("voicingCompareB") && effect.settings() == bankA;
    check("compact A B and copy still operate on all 48 parameters", comparison);
    const auto priorNeutral = effect.settings();
    const bool zero = clickButton("voicingNeutral") && effect.settings() == IntuitiveProcessor::Settings{};
    check("compact neutral and restore retain all 48 prior values", zero && clickButton("voicingNeutral") && effect.settings() == priorNeutral);
    panel.removeFromDesktop();

    juce::GenericAudioProcessorEditor generic(effect); Lv2ParameterEditor lv2(effect);
    for (const auto size : {juce::Point<int>{800, 350}, {960, 360}, {960, 426}, {960, 672}})
    {
        check(juce::String(size.x) + "x" + juce::String(size.y) + " generic and LV2 wrappers fit without a second outer scroll area",
            NativeEditorViewport::fitOwnedEditor(generic, size, 12) && NativeEditorViewport::fitOwnedEditor(lv2, size, 12)
            && juce::Point<int>(generic.getWidth(), generic.getHeight()) == size
            && juce::Point<int>(lv2.getWidth(), lv2.getHeight()) == size);
    }
    Builtin trim("Trim"); BuiltinEditor level(trim);
    juce::Component vendor; vendor.setSize(1379, 811); const auto vendorBounds = vendor.getBounds();
    check("the gain face fills its bay and unknown vendors remain outside responsive opt-in",
        NativeEditorViewport::fitOwnedEditor(level, {800, 350}, 12) && level.getBounds() == juce::Rectangle<int>(0, 0, 800, 350)
        && !NativeEditorViewport::fitOwnedEditor(vendor, {800, 350}, 12) && vendor.getBounds() == vendorBounds);
    check("undersized drawers retain readable owned minimums and scroll fallback", NativeEditorViewport::fitOwnedEditor(panel, {600, 250}, 12)
        && panel.getWidth() == 800 && panel.getHeight() == 350);
    // The stopped machine has a moving board. The live surface uses the
    // stationary metal outside the viewport. Both leave editor gestures alone.
    for (bool live : {false, true})
    {
        const auto tag = juce::String(live ? "running bay " : "draft bay ");
        juce::Component shell, board, control;
        PanelViewport bay;
        shell.setOpaque(true); shell.setSize(640, 380);
        shell.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        shell.addAndMakeVisible(bay); bay.setBounds(80, 20, 480, 340);
        auto& grip = live ? shell : board;
        bay.useBlankMetal(grip);
        control.setBounds(live ? 0 : 30, 0, 410, 657);
        board.setSize(460, 657);
        if (!live) board.addAndMakeVisible(control);
        bay.setViewedComponent(live ? &control : &board, false);
        shell.setVisible(true); pump();
        const auto event = [](juce::Component& item, int y, int flags = 0)
        {
            const auto time = juce::Time::getCurrentTime();
            return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {12.f, float(y)},
                juce::ModifierKeys(flags), 1, 0, 0, 0, 0, &item, &item, time, {12.f, 200.f}, time, 1, y != 200);
        };
        bay.mouseDown(event(grip, 200, juce::ModifierKeys::leftButtonModifier));
        bay.mouseDrag(event(grip, 126, juce::ModifierKeys::leftButtonModifier));
        const bool follows = bay.getViewPositionY() == 74;
        bay.mouseUp(event(grip, live ? 112 : 186));
        check(tag + "drag tracks screen coordinates through the final release", follows && bay.getViewPositionY() == 88);
        bay.mouseDown(event(control, 200, juce::ModifierKeys::leftButtonModifier));
        bay.mouseDrag(event(control, 90, juce::ModifierKeys::leftButtonModifier));
        bay.mouseUp(event(control, 90));
        check(tag + "an editor gesture never grabs its surround", bay.getViewPositionY() == 88);
        juce::MouseWheelDetails wheel{}; wheel.deltaY = -.25f; wheel.isSmooth = true;
        if (live) bay.mouseWheelMove(event(grip, 64), wheel);
        else grip.mouseWheelMove(event(grip, 64), wheel);
        check(tag + "trackpad advances once without changing the plugin size",
            bay.getViewPositionY() == 168 && control.getHeight() == 657 && control.getWidth() == 410);
        const auto scroll = [&](float delta)
        {
            wheel.deltaY = delta;
            if (live) bay.mouseWheelMove(event(grip, 64), wheel);
            else grip.mouseWheelMove(event(grip, 64), wheel);
        };
        wheel.isSmooth = false;
        for (int i = 0; i < 8; ++i) scroll(-1.f / 512.f);
        check(tag + "precise wheel preserves fractional travel", bay.getViewPositionY() == 173);
        scroll(-.25f);
        const int mid = bay.getViewPositionY();
        scroll(.125f);
        const int reversed = bay.getViewPositionY();
        scroll(-1.f / 64.f);
        check(tag + "reversing direction and switching to a trackpad takes over at the visible position",
            mid > 173 && reversed < mid && bay.getViewPositionY() == reversed + 5);
        bay.setViewPosition(0, 168);
        bay.setEnabled(false);
        bay.mouseDown(event(grip, 200, juce::ModifierKeys::leftButtonModifier));
        bay.mouseUp(event(grip, 90));
        check(tag + "a frozen editor cannot move", bay.getViewPositionY() == 168);
        bay.setViewedComponent(nullptr, false);
        shell.setVisible(false); shell.removeFromDesktop();
    }
    auto result = juce::var(new juce::DynamicObject());
    result.getDynamicObject()->setProperty("cases", cases); result.getDynamicObject()->setProperty("count", cases.size());
    result.getDynamicObject()->setProperty("failed", failed); result.getDynamicObject()->setProperty("minimumFaderTravel", shortestTravel);
    result.getDynamicObject()->setProperty("scope", "Owned production editor geometry and native peer callbacks only; no physical OS input, vendor qualification, LV2 state sync, stream, device or audio proof.");
    return result;
}
}
