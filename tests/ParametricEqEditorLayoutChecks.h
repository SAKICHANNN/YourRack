#pragma once
#include "ui/ParametricEqEditor.h"
#include "ui/NativeEditorViewport.h"
#include <algorithm>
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
inline juce::var parametricEqEditorLayoutChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    const auto find = [](auto&& self, juce::Component& root, const juce::String& id) -> juce::Component*
    {
        if (root.getComponentID() == id) return &root;
        for (auto* child : root.getChildren()) if (auto* result = self(self, *child, id)) return result;
        return nullptr;
    };
    const auto pump = []
    {
#if JUCE_WINDOWS
        MSG message{}; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
#endif
    };
    for (auto mode : {ParametricEqProcessor::PhaseMode::minimumPhase, ParametricEqProcessor::PhaseMode::linearPhase})
    {
        const auto label = mode == ParametricEqProcessor::PhaseMode::linearPhase ? juce::String("linear: ") : juce::String("IIR: ");
        ParametricEqProcessor effect(mode); std::unique_ptr<juce::AudioProcessorEditor> owner(effect.createEditor());
        auto* panel = dynamic_cast<ParametricEqEditor*>(owner.get());
        check(label + "actual editor keeps its machine and original fourteen parameters", panel && effect.getParameters().size() == 14
            && effect.phaseMode() == mode && panel->getWidth() == 980 && panel->getHeight() == 420 && !effect.isPrepared());
        if (!panel) continue;
        panel->stopTimer(); panel->setVisible(true);
        if (panel->linear)
            check(label + "stopped editor explains the FIR delay floor without preparing audio",
                panel->linearInformation.getTooltip().contains(juce::String::fromUTF8("FIR 延迟至少"))
                && !effect.isPrepared() && effect.getLatencySamples() == 0);
        const auto slider = [&](const juce::String& id) { return dynamic_cast<juce::Slider*>(find(find, *panel, id)); };
        std::vector<juce::AudioProcessorParameter*> originalParameters;
        for (auto* p : effect.getParameters()) originalParameters.push_back(p);
        juce::MemoryBlock before; effect.getStateInformation(before); const auto latency = effect.getLatencySamples();
        const bool originalCaptured = before.getSize() > 0 && effect.stateSaveSucceeded();
        bool overview = !panel->detailed && !panel->compareA.isVisible() && panel->preamp.isRotary();
        const auto frontPlot = panel->plot();
        for (const auto size : {juce::Point<int>{740,360},juce::Point<int>{780,360},juce::Point<int>{900,360},juce::Point<int>{980,420},juce::Point<int>{1187,420},juce::Point<int>{1100,538}})
        {
            panel->setSize(size.x,size.y);
            juce::RectangleList<int> tiles;
            for (int i = 0; i < 5; ++i)
            {
                auto* dial=slider("band"+juce::String(i+1)+"Gain");
                auto* hz=slider("band"+juce::String(i+1)+"Hz");
                const auto box=dial ? panel->getLocalArea(dial,dial->getLocalBounds()) : juce::Rectangle<int>{};
                auto* hit=panel->getComponentAt(box.getCentre());
                overview &= dial && dial->getParentComponent()->isVisible() && dial->isVisible() && hz && !hz->isVisible()
                    && (hit==dial || dial->isParentOf(hit)) && !box.isEmpty() && !tiles.intersectsRectangle(box)
                    && !box.intersects(panel->preamp.getBounds()) && panel->bandBounds().contains(box)
                    && !panel->bandSelectors[size_t(i)].isVisible() && !panel->responseScreenBounds().intersects(box);
                tiles.add(box);
            }
            if (size.x == 740)
                overview &= panel->screenshot(directory.getChildFile(panel->linear?"peq-linear-small.png":"peq-minimum-small.png")).isEmpty();
            overview &= panel->getComponentAt(panel->detailView.getBounds().getCentre())==&panel->detailView
                && panel->preamp.isVisible() && panel->headroom.isVisible() && panel->actions.isVisible();
        }
        panel->setSize(980,420);
        panel->detailView.onClick();
        check(label+"five directly operable gains in the taller overview open precision without a new processor",
            overview && panel->detailed && frontPlot.getHeight()>panel->plot().getHeight());
        bool selections = true, fitting = true;
        for (int band = 0; band < 5; ++band)
        {
            auto& selector = panel->bandSelectors[size_t(band)]; selector.onClick();
            selections &= selector.isVisible() && selector.isEnabled() && selector.getWantsKeyboardFocus()
                && selector.getToggleState() && panel->selectedBand == band;
            for (int other = 0; other < 5; ++other)
            {
                auto* controls = find(find, *panel, "band" + juce::String(other + 1) + "Controls");
                selections &= controls && controls->isVisible() == (other == band);
            }
            const auto prefix = "band" + juce::String(band + 1);
            for (const auto* suffix : {"Hz", "Gain", "Q"})
            {
                auto* control = slider(prefix + suffix);
                if (juce::String(suffix) == "Q" && (band == 0 || band == 4)) { selections &= control == nullptr; continue; }
                fitting &= control && control->isVisible() && control->getHeight() == 84 && control->getTextBoxHeight() == 24
                    && control->getTextBoxWidth() == 112 && control->isDoubleClickReturnEnabled() && control->getWantsKeyboardFocus()
                    && panel->getLocalBounds().contains(panel->getLocalArea(control, control->getLocalBounds()))
                    && !panel->getLocalArea(control, control->getLocalBounds()).intersects(panel->responseScreenBounds());
            }
        }
        check(label + "all five bands are directly selectable using their original controls", selections);
        check(label + "selected frequency gain and bell width retain their full controls and numeric boxes", fitting);
        bool stableGeometry = true;
        panel->bandSelectors[2].onClick();
        for (const auto size : {juce::Point<int>{980,420}, juce::Point<int>{1187,420}})
        {
            panel->setSize(size.x,size.y); const auto bounds = panel->getLocalBounds();
            stableGeometry &= panel->plot().getHeight() >= 98 && bounds.contains(panel->responseScreenBounds())
                && bounds.contains(panel->bandBounds()) && !panel->responseScreenBounds().intersects(panel->bandBounds());
            std::vector<juce::Component*> top{&panel->preamp,&panel->headroom,&panel->actions,&panel->compareA,
                &panel->compareB,&panel->copyTuningButton,&panel->undoEq,&panel->redoEq,&panel->detailView};
            for (auto& button : panel->bandSelectors) top.push_back(&button);
            for (size_t i=0;i<top.size();++i)
            {
                stableGeometry &= top[i]->isVisible() && bounds.contains(top[i]->getBounds())
                    && !top[i]->getBounds().intersects(panel->responseScreenBounds());
                for(size_t j=0;j<i;++j) stableGeometry &= !top[i]->getBounds().intersects(top[j]->getBounds());
            }
            check(label + "production panel render " + juce::String(size.x), panel->screenshot(directory.getChildFile(
                (panel->linear ? "linear-eq-" : "parametric-eq-") + juce::String(size.x) + "x420.png")).isEmpty());
        }
        juce::MemoryBlock after; effect.getStateInformation(after);
        check(label + "selection and resizing preserve original state latency and all fourteen parameter identities", stableGeometry && originalCaptured
            && effect.stateSaveSucceeded() && before == after
            && effect.getLatencySamples() == latency && !effect.isPrepared()
            && std::equal(originalParameters.begin(),originalParameters.end(),effect.getParameters().begin()));
        auto* hz = slider("band3Hz"); auto* gain = slider("band3Gain");
        const auto startSettings = effect.settings(); const auto area = panel->plot();
        const double maxHz = std::min(20000.0,panel->displayRate()*.45);
        const auto& band = startSettings.bands[2];
        const juce::Point<float> at{area.getX()+float(std::log(double(band.frequencyHz)/20)/std::log(maxHz/20))*area.getWidth(),
            area.getCentreY()-band.gainDb/24*area.getHeight()*.5f};
        const auto event = [&](juce::Component* target,juce::Point<float> point,juce::Point<float> initial,bool dragged,int clicks=1)
        { const auto now=juce::Time::getCurrentTime(); return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,
            juce::ModifierKeys::leftButtonModifier,1,0,0,0,0,target,target,now,initial,now,clicks,dragged); };
        panel->bandSelectors[0].onClick(); panel->mouseDown(event(panel,at,at,false));
        panel->mouseDrag(event(panel,at.translated(24,-12),at,true));
        const bool live = panel->selectedBand == 2 && panel->dragging == 2 && effect.settings().bands[2] != band;
        panel->mouseUp(event(panel,at.translated(24,-12),at,true));
        check(label + "a curve node directly selects the same band and changes its target before mouse up", live && panel->dragging == -1);
        check(label + "curve changes keep one complete native undo gesture", !panel->undoStates.empty() && !panel->historyGestures);
        panel->setPreviewSampleRate(44100);
        effect.setParameterPlain("band5Hz", 20000);
        effect.setParameterPlain("band5Gain", 3.17f);
        const auto edgeBand = effect.settings().bands[4];
        const juce::Point<float> edge{area.getRight() - 4.f,
            area.getCentreY() - edgeBand.gainDb / 24 * area.getHeight() * .5f};
        panel->mouseDown(event(panel, edge, edge, false));
        panel->mouseDrag(event(panel, edge.translated(0, -12), edge, true));
        const auto raisedBand = effect.settings().bands[4];
        check(label + "vertical drag preserves a frequency beyond the plot's right edge",
            panel->displayRate() == 44100 && edgeBand.frequencyHz > 44100 * .45 && panel->dragging == 4
            && raisedBand.frequencyHz == edgeBand.frequencyHz && raisedBand.gainDb > edgeBand.gainDb);
        panel->mouseDrag(event(panel, edge.translated(-24, 0), edge, true));
        const auto movedBand = effect.settings().bands[4];
        check(label + "returning to the initial height restores exact gain during horizontal drag",
            movedBand.frequencyHz < edgeBand.frequencyHz && movedBand.gainDb == edgeBand.gainDb);
        panel->mouseDrag(event(panel, edge, edge, true));
        panel->mouseUp(event(panel, edge, edge, true));
        check(label + "returning to the initial pointer position restores both parameters exactly",
            effect.settings().bands[4] == edgeBand);
        panel->setPreviewSampleRate(48000);
        panel->bandSelectors[2].onClick();
        panel->flat.onClick(); pump();
        if (hz && gain)
        {
            auto numeric = [](juce::Slider& control) -> juce::Label*
            { for(auto* child:control.getChildren()) if(auto* value=dynamic_cast<juce::Label*>(child))return value;return nullptr; };
            auto* value = numeric(*hz); hz->showTextBox();
            juce::Component::SafePointer<juce::TextEditor> text(value ? value->getCurrentTextEditor() : nullptr);
            const float old = effect.settings().bands[2].frequencyHz;
            if (text) text->setText("2kHz",false);
            panel->setSize(980,420); panel->setSize(1187,420);
            check(label + "the original numeric draft survives fit without being applied", value && text
                && value->getCurrentTextEditor()==text.getComponent() && text->getText()=="2kHz" && effect.settings().bands[2].frequencyHz==old);
            if(text) text->keyPressed(juce::KeyPress(juce::KeyPress::returnKey)); pump();
            check(label + "frequency text commits through the original parameter attachment", std::abs(effect.settings().bands[2].frequencyHz-2000)<.1f);
            hz->showTextBox(); text = value ? value->getCurrentTextEditor() : nullptr;
            if(text) {text->setText("not a frequency",false);text->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));} pump();
            check(label + "invalid frequency text keeps the current value", std::abs(effect.settings().bands[2].frequencyHz-2000)<.1f);
            gain->setValue(3,juce::sendNotificationSync);
            auto* compare=dynamic_cast<juce::TextButton*>(find(find,*panel,"band3Compare"));
            if(compare) compare->onClick(); const bool zero=effect.settings().bands[2].gainDb==0;
            if(compare) compare->onClick();
            check(label + "single-band zero dB comparison returns to its original gain", zero && effect.settings().bands[2].gainDb==3);
            const auto point=juce::Point<float>(float(gain->getWidth())/2,28);
            gain->mouseDoubleClick(event(gain,point,point,false,2));
            check(label + "the original gain knob still double-clicks back to default", effect.settings().bands[2].gainDb==0);
            panel->cancelPendingUpdate(); panel->observedResponsePresentation.reset();
            gain->setValue(4,juce::sendNotificationSync); const bool scheduled=panel->isUpdatePending();
            panel->handleUpdateNowIfNeeded();
            check(label + "UI tuning updates the curve without waiting for the polling timer", scheduled && panel->observedResponsePresentation
                && panel->observedResponsePresentation->curve.settings==effect.settings());
        }
        const auto selectedSettings=effect.settings();panel->copyTuning();panel->switchTuning(1);const bool same=effect.settings()==selectedSettings;
        panel->switchTuning(0);
        check(label + "A B copy and recall keep the same targets and selected hardware controls", same && effect.settings()==selectedSettings && panel->selectedBand==2);
        juce::Viewport viewport;viewport.setScrollBarsShown(true,true);viewport.setScrollBarThickness(12);viewport.setBounds(0,0,1187,420);
        viewport.setViewedComponent(panel,false);const bool fit=NativeEditorViewport::fitOwnedEditor(*panel,{1187,420},12);
        const bool complete=fit && !viewport.getHorizontalScrollBar().isVisible() && !viewport.getVerticalScrollBar().isVisible();
        bool smallWindow = true;
        for (const auto size : {juce::Point<int>{900,360},juce::Point<int>{780,360},juce::Point<int>{740,360}})
        {
            viewport.setBounds(0,0,size.x,size.y);
            smallWindow &= NativeEditorViewport::fitOwnedEditor(*panel,size,12)
                && panel->getWidth()==size.x && panel->getHeight()==size.y && panel->plot().getHeight()>=66
                && !viewport.getHorizontalScrollBar().isVisible() && !viewport.getVerticalScrollBar().isVisible()
                && !panel->preamp.getBounds().intersects(panel->headroom.getBounds())
                && !panel->preamp.getBounds().intersects(panel->bandSelectors.back().getBounds())
                && !panel->compareA.getBounds().intersects(panel->phaseInformation.getBounds())
                && panel->bandBounds().contains(panel->getLocalArea(hz,hz->getLocalBounds()))
                && panel->bandBounds().contains(panel->getLocalArea(gain,gain->getLocalBounds()));
        }
        check(label+"the compact rack fits the complete precision row",smallWindow
            && panel->screenshot(directory.getChildFile(panel->linear?"peq-linear-small-detail.png":"peq-minimum-small-detail.png")).isEmpty());
        const auto prior=effect.settings(); const auto undos=panel->undoStates.size();
        panel->detailView.onClick();
        auto* bass=slider("band1Gain");
        if (bass)
        {
            const juce::Slider::ScopedDragNotification gesture(*bass);
            bass->setValue(3.,juce::sendNotificationSync);
            panel->detailView.onClick();
            check(label+"an active gain stays on its original face and selects the matching curve point",
                !panel->detailed && panel->selectedBand==0 && effect.settings().bands[0].gainDb==3.f);
        }
        panel->detailView.onClick();
        const bool carried=panel->detailed && panel->selectedBand==0 && bass && bass==slider("band1Gain")
            && panel->undoStates.size()==undos+1 && bass->getValue()==3.;
        panel->undoEq.onClick();
        check(label+"the same gain gesture undoes from the detail row",carried && effect.settings()==prior);
        viewport.setBounds(0,0,720,324);NativeEditorViewport::fitOwnedEditor(*panel,{720,324},12);
        check(label + "ordinary drawers fit the complete owned EQ while smaller ones retain native scrolling", complete
            && panel->getWidth()>=740 && panel->getHeight()>=360 && viewport.getHorizontalScrollBar().isVisible() && viewport.getVerticalScrollBar().isVisible());
        viewport.setViewedComponent(nullptr,false);
    }
    auto* result=new juce::DynamicObject;result->setProperty("checks",checks);result->setProperty("count",checks.size());result->setProperty("failed",failed);
    result->setProperty("scope","Real device-free IIR and linear editor components, original curve/parameter/numeric/history callbacks and production raster. No FIR/audio rendering, physical OS input or native frame-rate qualification.");
    return juce::var(result);
}
}
