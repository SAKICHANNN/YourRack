#pragma once
#include "ui/NativeEditorViewport.h"
#include "audio/SpectralProcessor.h"
#include "audio/PeakLimiterProcessor.h"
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
inline juce::var spectralEditorLayoutChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks, geometry, numeric; int failed = 0;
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
        MSG message{}; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
#endif
        juce::Timer::callPendingTimersSynchronously();
    };
    constexpr std::array<const char*,13> ids{"depth","maxCut","selectivity","attack","release","lowHz","highHz","mix",
        "frequencyBias","focusHz","focusWidthOct","focusGainDb","stereoLink"};
    const auto value = [](SpectralProcessor& effect, const char* id)
    {
        for (auto* parameter : effect.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == id)
                return ranged->convertFrom0to1(ranged->getValue());
        return -99999.f;
    };
    directory.createDirectory();
    for (const auto mode : {SpectralProcessor::AnalysisMode::standard, SpectralProcessor::AnalysisMode::shortWindow, SpectralProcessor::AnalysisMode::bassLong})
    {
        SpectralProcessor effect(mode); std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());
        auto* panel = dynamic_cast<BuiltinEditor*>(editor.get()); const auto prefix = juce::String(int(mode)) + ": ";
        check(prefix+"actual spectral factory explicitly admits the shallow owned chassis",panel && effect.getParameters().size()==17
            && panel->supportsResponsiveSpectralLayout() && !panel->supportsResponsiveCompressorLayout()
            && panel->getWidth()==1080 && panel->getHeight()==426);
        if (!panel) continue;
        panel->stopTimer(); panel->setVisible(true); std::array<juce::Component*,13> originals{};
        for (size_t i=0;i<ids.size();++i) originals[i]=find(find,*panel,ids[i]);
        juce::MemoryBlock before,after; effect.getStateInformation(before); const auto latency=effect.getLatencySamples();
        bool fits=true, rendered=true, readableAxis=true; int smallestTravel=99999;
        for (int advanced=0;advanced<2;++advanced)
        {
            if (advanced) { panel->spectralDetails.onClick(); fits &= !panel->fascia.cachedImage().isValid(); }
            const juce::Point<int> size = mode==SpectralProcessor::AnalysisMode::standard ? juce::Point<int>{1080,426} : juce::Point<int>{1187,426};
            fits &= NativeEditorViewport::fitOwnedEditor(*panel,size,12) && panel->getWidth()==size.x && panel->getHeight()==size.y;
            const auto layout=panel->spectralLayout();
            for (const auto plot : {layout.reductionPlot, layout.focusPlot})
            {
                if (plot.isEmpty()) { readableAxis &= !advanced && plot == layout.focusPlot; continue; }
                const auto ticks = panel->spectralFrequencyTicks(plot, 20000);
                readableAxis &= ticks.front().x == juce::roundToInt(plot.getX()) && ticks.back().x == juce::roundToInt(plot.getRight());
                for (size_t i = 1; i < ticks.size(); ++i)
                    readableAxis &= ticks[i - 1].label.getRight() + 2 <= ticks[i].label.getX()
                        && ticks[i].label.getCentreX() == ticks[i].x;
                const auto atLowRate = panel->spectralFrequencyTicks(plot, 4000);
                readableAxis &= atLowRate[2].text && !atLowRate[3].text && !atLowRate[4].text;
            }
            std::vector<juce::Rectangle<int>> fixed{layout.title,layout.start,layout.details,layout.reduction,
                layout.dry,layout.difference,layout.listening};
            if (advanced) fixed.insert(fixed.end(),{layout.compareA,layout.compareB,layout.copy,layout.band,layout.restore,layout.focus});
            else fits &= layout.dry == layout.restore && layout.reduction.contains(layout.summary)
                && !layout.summary.intersects(layout.protectValue) && !layout.summary.intersects(layout.protectToggle);
            fits &= panel->toneA.isVisible() == bool(advanced) && panel->toneB.isVisible() == bool(advanced)
                && panel->toneCopy.isVisible() == bool(advanced) && panel->dryCompare.isVisible()
                && panel->returnCompare.isVisible() == bool(advanced);
            for (size_t i=0;i<fixed.size();++i)
            {
                fits &= panel->getLocalBounds().contains(fixed[i]);
                for (size_t j=i+1;j<fixed.size();++j) fits &= !fixed[i].intersects(fixed[j]);
            }
            auto* focus=find(find,*panel,"spectralFocusPlot"); auto* protection=find(find,*panel,"spectralProtectionPlot");
            fits &= focus && protection && focus->getBounds()==layout.focus && focus->isVisible()==bool(advanced)
                && protection->getBounds()==layout.reductionPlot.toNearestInt() && layout.reduction.toFloat().contains(layout.reductionPlot)
                && (advanced ? layout.reductionPlot.getHeight()==104 && layout.focusPlot.getHeight()==32
                    && layout.focus.getHeight()==82 && layout.focus.toFloat().contains(layout.focusPlot)
                    : layout.reductionPlot.getHeight()>160 && layout.focus.isEmpty() && layout.band.isEmpty())
                && !layout.protectToggle.intersects(layout.protectValue) && !layout.protectToggle.toFloat().intersects(layout.reductionPlot)
                && !layout.focus.intersects(layout.note) && !layout.note.intersects(layout.dry)
                && panel->getLocalBounds().contains(layout.note) && panel->getLocalBounds().contains(layout.listening)
                && !layout.listening.intersects(layout.difference);
            for (size_t i=0;i<ids.size();++i)
            {
                auto* slider=dynamic_cast<juce::Slider*>(find(find,*panel,ids[i])); juce::Label* label=nullptr;
                if (slider) for (auto* child:slider->getChildren()) if(auto* candidate=dynamic_cast<juce::Label*>(child)) label=candidate;
                if (!slider || !label) { fits=false;continue; }
                auto* control=slider->getParentComponent(); const bool visible=i==0 || advanced;
                const auto face=slider->getLookAndFeel().getSliderLayout(*slider);
                const int travel=slider->isHorizontal() ? juce::roundToInt(std::abs(slider->getPositionOfValue(slider->getMaximum())-slider->getPositionOfValue(slider->getMinimum()))) : 0;
                fits &= originals[i]==slider && control->getBounds()==layout.controls[i] && control->isVisible()==visible
                    && label->getWidth()==118 && label->getHeight()==26 && slider->isTextBoxEditable() && slider->getWantsKeyboardFocus()
                    && slider->isDoubleClickReturnEnabled() && (i<3 ? slider->isRotary() && face.sliderBounds.getHeight()>=91 : slider->isHorizontal() && travel>=90);
                if (i>=3) smallestTravel=juce::jmin(smallestTravel,travel);
                if (visible)
                {
                    fits &= panel->getLocalBounds().contains(panel->getLocalArea(label,label->getLocalBounds()))
                        && !control->getBounds().intersects(layout.note) && !control->getBounds().intersects(layout.reduction)
                        && !control->getBounds().intersects(layout.band) && !control->getBounds().intersects(layout.focus);
                    for (size_t j=i+1;j<ids.size();++j) if(j==0 || advanced) fits &= !control->getBounds().intersects(layout.controls[j]);
                }
            }
            auto* receipt=new juce::DynamicObject();receipt->setProperty("mode",int(mode));receipt->setProperty("advanced",bool(advanced));
            receipt->setProperty("width",size.x);receipt->setProperty("height",size.y);receipt->setProperty("minimumThumbTravel",smallestTravel);geometry.add(juce::var(receipt));
            rendered &= panel->screenshot(directory.getChildFile("spectral-"+juce::String(int(mode))+(advanced?"-advanced.png":"-front.png"))).isEmpty();
            bool compact = true;
            for (auto deskSize : {juce::Point<int>{920,360}, {960,390}, {1040,410}})
            {
                compact &= NativeEditorViewport::fitOwnedEditor(*panel,deskSize,12) && panel->getWidth()==deskSize.x && panel->getHeight()==deskSize.y;
                const auto mini=panel->spectralLayout();
                compact &= !mini.title.intersects(advanced ? mini.compareA : mini.start)
                    && !mini.protectToggle.intersects(mini.protectValue) && !mini.protectValue.intersects(mini.summary)
                    && !mini.protectToggle.toFloat().intersects(mini.reductionPlot)
                    && !mini.reduction.intersects(mini.listening) && !mini.note.intersects(mini.listening)
                    && !mini.reduction.intersects(mini.focus) && !mini.reduction.intersects(mini.band)
                    && (advanced ? mini.focusPlot.getHeight()>=20 && mini.reductionPlot.getHeight()>=50 : mini.reductionPlot.getHeight()>120);
                for (size_t i=0; i<ids.size(); ++i)
                {
                    auto* slider=dynamic_cast<juce::Slider*>(originals[i]);
                    if (!slider || slider->getParentComponent()->isVisible()!=(i==0||advanced)) { compact=false; continue; }
                    if (i && !advanced) continue;
                    const auto box=slider->getLookAndFeel().getSliderLayout(*slider);
                    const auto dial=panel->getLocalArea(slider,box.sliderBounds);
                    const auto readout=panel->getLocalArea(slider,box.textBoxBounds);
                    auto* hit=panel->getComponentAt(dial.getCentre());
                    compact &= dial.getWidth()>=30 && dial.getHeight()>=14 && !dial.intersects(readout)
                        && panel->getLocalBounds().contains(readout) && panel->getLocalBounds().contains(dial)
                        && !mini.note.intersects(readout) && !mini.reduction.intersects(dial) && (hit==slider || slider->isParentOf(hit));
                }
                if (deskSize.x==920 && mode==SpectralProcessor::AnalysisMode::standard)
                    rendered &= panel->screenshot(directory.getChildFile(advanced?"spectral-compact-advanced.png":"spectral-compact-front.png")).isEmpty();
            }
            check(prefix+(advanced?"compact advanced controls have individual pointer targets":"compact depth dial and listening strip fit without scrolling"),compact);
            NativeEditorViewport::fitOwnedEditor(*panel,size,12);
        }
        effect.getStateInformation(after);
        check(prefix+"frequency labels stay separated and centered on their actual ticks", readableAxis);
        check(prefix+"front and all thirteen advanced controls share complete readable geometry and original identities",fits);
        check(prefix+"disclosure and fitting preserve exact state latency and stopped observations",before==after && latency==effect.getLatencySamples()
            && !effect.isPrepared() && effect.reductionDisplay().frames==0 && effect.reductionDisplay().sampleRate==0);
        check(prefix+"front and advanced production renders write",rendered);
        panel->toneB.onClick();
        effect.setParameterPlain("depth", .73f);
        effect.setParameterPlain("stereoLink", 37.f);
        effect.setParameterPlain("protectEnabled", 1);
        juce::MemoryBlock tunedB, copied;
        effect.getStateInformation(tunedB);
        panel->toneA.onClick(); panel->toneCopy.onClick(); panel->timerCallback();
        effect.getStateInformation(copied);
        check(prefix + "copy offers undo without touching the active spectral state",
            copied == before && panel->toneCopy.isEnabled() && panel->toneCopy.getButtonText() == juce::String::fromUTF8("撤销复制"));
        if (mode == SpectralProcessor::AnalysisMode::standard)
            check(prefix + "spectral copy panel render", panel->screenshot(directory.getChildFile("spectral-copy.png")).isEmpty());
        effect.setParameterPlain("depth", .61f);
        panel->toneCopy.onClick();
        const bool editKept = std::abs(value(effect, "depth") - .61f) < .001;
        panel->toneB.onClick(); effect.getStateInformation(copied);
        check(prefix + "undo restores B including protection and link without losing subsequent A edits",
            editKept && copied == tunedB && panel->toneCopy.getButtonText() != juce::String::fromUTF8("撤销复制"));
        panel->toneCopy.onClick();
        effect.setStateInformation(before.getData(), int(before.getSize()));
        effect.tuningComparisonSelection();
        effect.setParameterPlain("depth", .47f);
        panel->toneCopy.onClick(); // The visible action is still Undo, but it expired during the reload.
        panel->toneB.onClick(); effect.getStateInformation(copied);
        check(prefix + "stale undo cannot overwrite the newly loaded alternate bank", copied == before);
        effect.setStateInformation(before.getData(), int(before.getSize()));
        panel->timerCallback();
        check(prefix + "successful reload retires copy undo and equal banks disable copy",
            effect.stateWasAccepted() && panel->toneA.getToggleState() && !panel->toneCopy.isEnabled());
        if (mode!=SpectralProcessor::AnalysisMode::standard) continue;
        panel->addToDesktop(juce::ComponentPeer::windowIsTemporary);panel->setVisible(true);pump();
        constexpr std::array<const char*,13> texts{"0.6","6 dB","12 dB","25 ms","250 ms","300 Hz","10kHz","0.6","2 dB/oct","2kHz","1.5 oct","3 dB","75 %"};
        constexpr std::array<float,13> targets{.6f,6,12,25,250,300,10000,.6f,2,2000,1.5f,3,75};
        bool entries=panel->getPeer()!=nullptr,drafts=entries,defaults=entries,live=entries;
        for (size_t i=0;i<ids.size();++i)
        {
            auto* slider=dynamic_cast<juce::Slider*>(originals[i]);juce::Label* label=nullptr;
            if(slider) for(auto* child:slider->getChildren()) if(auto* candidate=dynamic_cast<juce::Label*>(child)) label=candidate;
            if(!slider || !label) {entries=drafts=defaults=live=false;continue;}
            slider->setValue(slider->getDoubleClickReturnValue(),juce::sendNotificationSync);pump();
            label->showEditor();juce::Component::SafePointer<juce::Label> savedLabel(label);
            juce::Component::SafePointer<juce::TextEditor> text(label->getCurrentTextEditor());const auto old=value(effect,ids[i]);
            auto* receipt=new juce::DynamicObject();receipt->setProperty("parameter",ids[i]);numeric.add(juce::var(receipt));
            if(text)
            {
                text->setText(texts[i],false);NativeEditorViewport::fitOwnedEditor(*panel,{1187,426},12);panel->refreshSpectralAdvanced();pump();
                const bool kept=savedLabel && text && savedLabel->getCurrentTextEditor()==text.getComponent() && text->getText()==texts[i]
                    && value(effect,ids[i])==old && panel->getLocalBounds().contains(panel->getLocalArea(text.getComponent(),text->getLocalBounds()));
                drafts &= kept;receipt->setProperty("draftRetained",kept);
                if(text) text->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
                const auto until=juce::Time::getMillisecondCounterHiRes()+200.;
                while(savedLabel && savedLabel->isBeingEdited() && juce::Time::getMillisecondCounterHiRes()<until) {pump();juce::Thread::sleep(1);}
                const bool committed=savedLabel && !savedLabel->isBeingEdited() && std::abs(value(effect,ids[i])-targets[i])<.001f;
                const bool invalid=slider->valueFromTextFunction && std::abs(slider->valueFromTextFunction("invalid")-value(effect,ids[i]))<.001
                    && std::abs(slider->valueFromTextFunction("999999")-value(effect,ids[i]))<.001;
                entries &= committed && invalid;receipt->setProperty("committed",committed);receipt->setProperty("invalidRetained",invalid);
            }
            else {entries=drafts=false;receipt->setProperty("editorOpened",false);}
            const auto face=slider->getLookAndFeel().getSliderLayout(*slider).sliderBounds;
            const auto time=juce::Time::getCurrentTime();juce::Point<float> point=slider->isHorizontal()
                ? juce::Point<float>(float(slider->getPositionOfValue(slider->getValue())),float(face.getCentreY())) : face.toFloat().getCentre();
            const auto event=[&](juce::Point<float> at,int clicks=1)
            {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),at,juce::ModifierKeys::leftButtonModifier,
                1,0,0,0,0,slider,slider,time,point,time,clicks,at!=point);};
            slider->mouseDoubleClick(event(point,2));const bool reset=std::abs(value(effect,ids[i])-slider->getDoubleClickReturnValue())<.001;
            defaults &= reset;receipt->setProperty("defaultRestored",reset);
            if(slider->isHorizontal()) point.x=float(slider->getPositionOfValue(slider->getValue()));
            const auto initial=value(effect,ids[i]);const auto drag=slider->isHorizontal()?point.translated(initial==slider->getMaximum()?-20.f:20.f,0):point.translated(0,-28);
            slider->mouseDown(event(point));slider->mouseDrag(event(drag));
            const bool updated=value(effect,ids[i])!=initial && std::abs(value(effect,ids[i])-slider->getValue())<.001;
            live &= updated;receipt->setProperty("liveBeforeRelease",updated);slider->mouseUp(event(drag));
            NativeEditorViewport::fitOwnedEditor(*panel,{1080,426},12);
        }
        check("thirteen original numeric editors commit units and reject invalid values",entries);
        check("thirteen numeric drafts retain their Label and text through shallow drawer resizing",drafts);
        check("three rotaries and ten horizontal faders keep double-click defaults and live attachment delivery",defaults && live);
        auto* focus=find(find,*panel,"spectralFocusPlot");auto* protection=find(find,*panel,"spectralProtectionPlot");
        effect.setParameterPlain("focusHz",1000);effect.setParameterPlain("focusGainDb",0);effect.setParameterPlain("focusWidthOct",1);
        const auto layout=panel->spectralLayout();const auto area=layout.focusPlot-(focus?focus->getPosition().toFloat():juce::Point<float>{});
        const juce::Point<float> down(area.getX()+area.getWidth()*float(std::log(50.)/std::log(1000.)),area.getCentreY());
        const auto time=juce::Time::getCurrentTime();
        const auto event=[&](juce::Component* target,juce::Point<float> at,juce::Point<float> start)
        {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),at,juce::ModifierKeys::leftButtonModifier,
            1,0,0,0,0,target,target,time,start,time,1,at!=start);};
        bool focusEdits=focus && focus->isVisible();
        if(focus)
        {
            const auto drag=down.translated(20,-12);focus->mouseDown(event(focus,down,down));focus->mouseDrag(event(focus,drag,down));focus->mouseUp(event(focus,drag,down));
            focusEdits &= std::abs(value(effect,"focusHz")-1000*std::pow(1000.,20./area.getWidth()))<1 && value(effect,"focusGainDb")==2;
            juce::MouseWheelDetails wheel{};wheel.deltaY=120.f/512.f;focus->mouseWheelMove(event(focus,down,down),wheel);
            focusEdits &= std::abs(value(effect,"focusWidthOct")-1.23f)<.001 && focus->keyPressed(juce::KeyPress(juce::KeyPress::homeKey)) && value(effect,"focusGainDb")==0;
        }
        check("shared Focus geometry drives logarithmic drag width wheel and keyboard on the real parameters",focusEdits);
        panel->protect.setToggleState(true,juce::sendNotificationSync);const float oldLow=value(effect,"protectLowHz");
        const juce::Point<float> boundary(float(protection?protection->getWidth():0)*float(std::log(oldLow/20.)/std::log(1000.)),float(protection?protection->getHeight()-7:0));
        bool protectEdits=protection && value(effect,"protectEnabled")==1 && protection->hitTest(juce::roundToInt(boundary.x),juce::roundToInt(boundary.y));
        if(protection)
        {
            const auto drag=boundary.translated(12,0);protection->mouseDown(event(protection,boundary,boundary));protection->mouseDrag(event(protection,drag,boundary));protection->mouseUp(event(protection,drag,boundary));
            protectEdits &= std::abs(value(effect,"protectLowHz")-std::round(oldLow*std::pow(1000.,12./protection->getWidth())))<=1;
            const auto high=value(effect,"protectHighHz");protectEdits &= protection->keyPressed(juce::KeyPress(juce::KeyPress::endKey))
                && protection->keyPressed(juce::KeyPress(juce::KeyPress::rightKey)) && value(effect,"protectHighHz")>high;
        }
        check("visible protection toggle and shared reduction-screen boundary edit their original parameters",protectEdits);
        effect.setParameterPlain("depth",.51f);panel->toneCopy.onClick();panel->toneB.onClick();effect.setParameterPlain("depth",.74f);panel->toneA.onClick();
        bool comparison=std::abs(value(effect,"depth")-.51f)<.001;
        effect.setParameterPlain("mix",.67f);effect.setParameterPlain("delta",1);panel->dryCompare.onClick();
        effect.getStateInformation(before);for(int i=0;i<4;++i)panel->spectralDetails.onClick();effect.getStateInformation(after);
        comparison &= before==after && panel->comparisonReturn && value(effect,"mix")==0 && value(effect,"delta")==0;
        panel->toneB.onClick();panel->returnCompare.onClick();comparison &= std::abs(value(effect,"depth")-.74f)<.001
            && std::abs(value(effect,"mix")-.67f)<.001 && value(effect,"delta")==1;
        check("same-height disclosure retains A B banks and the exact dry-return listening snapshot",comparison);
        effect.setParameterPlain("mix", .43f);
        effect.setParameterPlain("delta", 0);
        panel->dryCompare.onClick();
        panel->delta.setToggleState(true, juce::sendNotificationSync);
        panel->refreshComparison();
        bool audition = value(effect, "delta") == 1 && panel->returnCompare.isEnabled();
        panel->dryCompare.onClick();
        audition &= value(effect, "delta") == 0 && value(effect, "mix") == 0 && panel->returnCompare.isEnabled();
        panel->delta.setToggleState(true, juce::sendNotificationSync);
        panel->returnCompare.onClick();
        check("switching between raw and removed audio retains the exact original processed mix",
            audition && std::abs(value(effect, "mix") - .43f) < .001f && value(effect, "delta") == 0
            && !panel->returnCompare.isEnabled());
        panel->dryCompare.onClick();
        panel->delta.setToggleState(true, juce::sendNotificationSync);
        effect.setParameterPlain("mix", .21f);
        effect.setParameterPlain("mix", 0);
        panel->returnCompare.onClick();
        check("manual mix edits supersede an older comparison even after returning to zero",
            value(effect, "mix") == 0 && value(effect, "delta") == 1 && !panel->returnCompare.isEnabled());
        panel->removeFromDesktop();
        juce::Viewport viewport;viewport.setScrollBarsShown(true,true);viewport.setScrollBarThickness(12);viewport.setViewedComponent(panel,false);
        viewport.setBounds(0,0,1187,426);NativeEditorViewport::fitOwnedEditor(*panel,{1187,426},12);
        const bool ordinary=!viewport.getHorizontalScrollBar().isVisible() && !viewport.getVerticalScrollBar().isVisible();
        viewport.setBounds(0,0,920,360); NativeEditorViewport::fitOwnedEditor(*panel,{920,360},12);
        const bool compact=!viewport.getHorizontalScrollBar().isVisible() && !viewport.getVerticalScrollBar().isVisible();
        viewport.setBounds(0,0,800,320); NativeEditorViewport::fitOwnedEditor(*panel,{800,320},12);
        check("ordinary and compact drawers need no scrollbar while undersized drawers retain native access",ordinary && compact
            && panel->getWidth()>=920 && panel->getHeight()>=360 && viewport.getHorizontalScrollBar().isVisible() && viewport.getVerticalScrollBar().isVisible());
        viewport.setViewedComponent(nullptr,false);
    }
    PeakLimiterProcessor limiter;BuiltinEditor outputPanel(limiter);outputPanel.stopTimer();
    Builtin warmth("Warmth");BuiltinEditor fixedWarmth(warmth);fixedWarmth.stopTimer();const auto warmthBounds=fixedWarmth.getBounds();
    juce::Component vendor;vendor.setSize(1379,811);const auto vendorBounds=vendor.getBounds();
    check("the limiter owns an independent output layout without admitting simple Warmth or vendor editors",
        !outputPanel.supportsResponsiveSpectralLayout() && outputPanel.supportsResponsiveOutputLayout()
        && NativeEditorViewport::fitOwnedEditor(outputPanel, {1187, 426}, 12)
        && outputPanel.getWidth() == 1187 && outputPanel.getHeight() == 426
        && !NativeEditorViewport::fitOwnedEditor(fixedWarmth,{1187,426},12) && fixedWarmth.getBounds()==warmthBounds
        && !NativeEditorViewport::fitOwnedEditor(vendor,{1187,426},12) && vendor.getBounds()==vendorBounds);
    auto* result=new juce::DynamicObject();result->setProperty("checks",checks);result->setProperty("count",checks.size());result->setProperty("failed",failed);
    result->setProperty("geometry",geometry);result->setProperty("numericDetails",numeric);
    result->setProperty("scope","Three actual unprepared Spectral modes; shared production layout and original attached controls, explicit Label editor API and component event callbacks. No OS typing/click, audio blocks, measured reduction, device, hardware, native FPS or input-latency qualification.");
    return juce::var(result);
}
}
