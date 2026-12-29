#pragma once
#include "audio/TransparentToneProcessor.h"
#include "audio/IntuitiveProcessor.h"
#include "audio/PluginLibrary.h"
#include "ui/TransparentToneEditor.h"
#include "ui/NativeEditorViewport.h"
#include "NativeEditorClick.h"
#include <functional>
#include <limits>
#include <numbers>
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
template<class Check>
void runTransparentToneChecks(Check&& check,const juce::File& directory)
{
    const auto find=[](auto&& self,juce::Component& root,const juce::String& id)->juce::Component*{
        if(root.getComponentID()==id)return &root;for(auto* c:root.getChildren())if(auto* found=self(self,*c,id))return found;return nullptr;
    };
    auto owner=std::make_unique<TransparentToneProcessor>();auto& effect=*owner;effect.prepareToPlay(48000,256);
    check("Transparent Tone prepares with zero added latency",effect.isPrepared()&&effect.getLatencySamples()==0);
    effect.setParameterPlain("warmth",.6f);effect.setParameterPlain("air",-.4f);
    juce::MemoryBlock state;effect.getStateInformation(state);auto copy=std::make_unique<TransparentToneProcessor>();copy->setStateInformation(state.getData(),int(state.getSize()));juce::MemoryBlock recalled;copy->getStateInformation(recalled);
    check("Transparent Tone TNP1 exact28byte signed target roundtrip",effect.stateSaveSucceeded()&&copy->stateWasAccepted()&&state.getSize()==28&&state==recalled&&copy->settings()==effect.settings());
    auto invalid=state;static_cast<uint8_t*>(invalid.getData())[27]=0x7f;const auto original=effect.settings();effect.setStateInformation(invalid.getData(),int(invalid.getSize()));
    check("Transparent Tone corrupt target rejected atomically",!effect.stateWasAccepted()&&effect.settings()==original);
    check("Transparent Tone rejects invalid plain targets",!effect.setParameterPlain("warmth",1.01f)&&!effect.setParameterPlain("air",std::numeric_limits<float>::quiet_NaN())&&effect.settings()==original);
    {
        // Same full processor boundary and untouched input level. Retain the
        // legacy result, not a fitted loudness/EQ-normalized comparison.
        juce::Array<juce::var> rows;double cleanRatio=1;
        const auto measure=[&](juce::AudioProcessor& processor,const juce::String& name,bool clean){
            processor.prepareToPlay(48000,256);std::array<std::complex<double>,6> sums{};juce::MidiBuffer midi;bool finite=true;double peak=0;
            for(int block=0;block<375;++block){juce::AudioBuffer<float> audio(2,256);for(int n=0;n<256;++n){const int index=block*256+n;const auto value=float(.5*std::sin(2*std::numbers::pi*1000*double(index)/48000));audio.setSample(0,n,value);audio.setSample(1,n,value);}processor.processBlock(audio,midi);for(int n=0;n<256;++n){const int index=block*256+n;const double value=audio.getSample(0,n);finite &= std::isfinite(value);peak=std::max(peak,std::abs(value));if(index>=48000)for(size_t harmonic=0;harmonic<sums.size();++harmonic)sums[harmonic]+=value*std::polar(1.,-2*std::numbers::pi*1000*double(harmonic+1)*double(index)/48000);}}
            const double fundamental=std::abs(sums[0])*2/48000;double energy=0;juce::Array<juce::var> amplitudes;for(size_t n=0;n<sums.size();++n){const auto amplitude=std::abs(sums[n])*2/48000;amplitudes.add(amplitude);if(n)energy+=amplitude*amplitude;}const double ratio=fundamental>0?std::sqrt(energy)/fundamental:1;
            auto* row=new juce::DynamicObject();row->setProperty("case",name);row->setProperty("sourcePeak",.5);row->setProperty("outputPeak",peak);row->setProperty("fundamentalAmplitude",fundamental);row->setProperty("harmonicAmplitudes1Through6",juce::var(amplitudes));row->setProperty("harmonicRatio2Through6",ratio);row->setProperty("finite",finite);row->setProperty("reportedLatency",processor.getLatencySamples());rows.add(juce::var(row));if(clean)cleanRatio=ratio;
        };
        auto legacy=std::make_unique<IntuitiveProcessor>();legacy->setParameterPlain("warmth",-1);measure(*legacy,"Legacy IVP1 warmth -100%",false);
        auto transparent=std::make_unique<TransparentToneProcessor>();transparent->setParameterPlain("warmth",-1);measure(*transparent,"Transparent Tone warmth -100%",true);
        auto* report=new juce::DynamicObject();report->setProperty("sampleRate",48000);report->setProperty("frequencyHz",1000);report->setProperty("analysisStartSample",48000);report->setProperty("analysisSamples",48000);report->setProperty("cases",juce::var(rows));report->setProperty("scope","Offline processor PCM only; no acoustic, audibility or all-frequency aliasing claim.");
        const bool written=directory.getChildFile("transparent-tone-comparison.json").replaceWithText(juce::JSON::toString(juce::var(report)));
        check("Transparent Tone negative warmth has no intentional harmonic products in real processor PCM",written&&cleanRatio<2e-6);
    }
    {
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());auto* panel=dynamic_cast<TransparentToneEditor*>(editor.get());
        check("Transparent Tone opens dedicated six-fader hardware panel",panel!=nullptr);
        if(panel){
            panel->addToDesktop(juce::ComponentPeer::windowIsTemporary);panel->setVisible(true);
            constexpr std::array<const char*,6> expected{"extension","weight","warmth","body","brightness","air"};
            std::size_t column=0;
            int previousX=-1;
            bool ordered=true;
            for(auto* component:juce::KeyboardFocusTraverser{}.getAllComponents(panel))
                if(auto* slider=dynamic_cast<juce::Slider*>(component)){
                    const auto x=panel->getLocalArea(slider,slider->getLocalBounds()).getCentreX();
                    ordered &= column<expected.size() && slider->getComponentID()==expected[column] && x>previousX;
                    previousX=x;
                    ++column;
                }
            check("Transparent Tone keyboard traversal and strip positions follow 45 Hz through 10 kHz",ordered&&column==expected.size());
            bool live=true,reset=true,entry=true,layout=panel->isShowing();
            for(const auto& d:TransparentToneKernel::descriptors()){
                auto* slider=dynamic_cast<juce::Slider*>(find(find,*panel,d.id));if(!slider){live=reset=entry=layout=false;continue;}
                layout &= slider->getSliderStyle()==juce::Slider::LinearVertical&&slider->getHeight()>200&&panel->getLocalBounds().contains(panel->getLocalArea(slider,slider->getLocalBounds()));
                slider->setValue(.333,juce::sendNotificationSync);size_t index=0;for(const auto& item:TransparentToneKernel::descriptors()){if(juce::String(item.id)==d.id)break;++index;}
                live &= index<6&&std::abs(effect.settings()[index]-.333f)<.0011;
                const auto time=juce::Time::getCurrentTime();const juce::Point<float> point(float(slider->getWidth())/2,60);
                const juce::MouseEvent dbl(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,slider,slider,time,point,time,2,false);
                slider->mouseDoubleClick(dbl);reset &= slider->getDoubleClickReturnValue()==0&&effect.settings()[index]==0;
                juce::Label* label=nullptr;for(auto* c:slider->getChildren())if(auto* l=dynamic_cast<juce::Label*>(c))label=l;
                if(!label){entry=false;continue;}
                const auto clickPoint=label->getLocalBounds().getCentre().toFloat();const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(),clickPoint,juce::ModifierKeys(),1,0,0,0,0,label,label,time,clickPoint,time,1,false);
                static_cast<juce::Component*>(label)->mouseUp(click);auto* input=label->getCurrentTextEditor();entry &= input!=nullptr;
                if(input){input->setText("-42.5%",false);input->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
#if JUCE_WINDOWS
                    const auto deadline=GetTickCount64()+250;while(label->isBeingEdited()&&GetTickCount64()<deadline){MSG message;while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){TranslateMessage(&message);DispatchMessageW(&message);}if(label->isBeingEdited())Sleep(1);}
#else
                    label->hideEditor(false);
#endif
                    entry &= !label->isBeingEdited()&&std::abs(effect.settings()[index]+.425f)<.0011;
                }
            }
            check("Transparent Tone all six faders reachable with native scale layout",layout);
            check("Transparent Tone all six faders publish live and doubleclick0",live&&reset);
            check("Transparent Tone all six single-click numerical editors commit Return",entry);
            auto* neutral=dynamic_cast<juce::TextButton*>(find(find,*panel,"toneNeutral"));
            const auto pressNeutral = [&] { if (neutral && neutral->onClick) neutral->onClick(); };
            {
                using Targets = TransparentToneProcessor::Settings;
                const auto prior = effect.settings();
                const auto clearTitle = juce::String::fromUTF8("全部归零");
                const auto undoTitle = juce::String::fromUTF8("撤销归零");
                const auto buttonShows = [&](const juce::String& title)
                { return neutral && neutral->getTitle() == title && neutral->getButtonText() == title; };
                auto baseline = std::make_unique<TransparentToneProcessor>();
                bool matches = baseline->recallCurve(prior);
                effect.prepareToPlay(48000,256);
                baseline->prepareToPlay(48000,256);
                juce::AudioBuffer<float> a(2,256), b(2,256);
                juce::MidiBuffer midi;
                int frame = 0;
                const auto compareBlock = [&]
                {
                    for (int n=0;n<256;++n,++frame)
                        for (int ch=0;ch<2;++ch)
                        {
                            const auto sample = float(.125*std::sin(2*std::numbers::pi*(ch ? 2137. : 97.)*frame/48000.));
                            a.setSample(ch,n,sample); b.setSample(ch,n,sample);
                        }
                    effect.processBlock(a,midi); baseline->processBlock(b,midi);
                    matches &= a.getMagnitude(0,256)>.001f;
                    for (int ch=0;ch<2;++ch)
                        for (int n=0;n<256;++n)
                            matches &= std::isfinite(a.getSample(ch,n)) && a.getSample(ch,n)==b.getSample(ch,n);
                };
                for(int i=0;i<4;++i) compareBlock();
                // Force an intervening audio block and preset read on the third
                // notification, when neither curve is present in all six controls.
                struct ReadDuringEdit final : juce::AudioProcessorParameter::Listener
                {
                    std::function<void()> render;
                    void parameterValueChanged(int,float) override { render(); }
                    void parameterGestureChanged(int,bool) override {}
                } listener;
                int reads = 0;
                bool isolated = true;
                listener.render = [&]
                {
                    ++reads;
                    compareBlock();
                    juce::MemoryBlock partial(4,true);
                    effect.getStateInformation(partial);
                    isolated &= !effect.stateSaveSucceeded() && partial.getSize()==0
                        && !effect.recallCurve(prior) && !effect.setParameterPlain("air",.5f);
                };
                auto* middle = effect.getParameters()[2];
                middle->addListener(&listener);
                const bool enabled = neutral && neutral->isEnabled() && buttonShows(clearTitle);
                pressNeutral();
                check("Transparent Tone neutral button clears only its six targets",
                    enabled && effect.settings()==Targets{} && buttonShows(undoTitle) && neutral->isEnabled()
                    && panel->screenshot(directory.getChildFile("transparent-tone-restore.png")).isEmpty());
                matches &= baseline->recallCurve({});
                for (int i=0;i<8;++i) compareBlock();
                pressNeutral();
                middle->removeListener(&listener);
                matches &= baseline->recallCurve(prior);
                for (int i=0;i<8;++i) compareBlock();
                check("Transparent Tone undo restores all six exact values without introducing latency",
                    prior!=Targets{} && effect.settings()==prior && buttonShows(clearTitle) && effect.getLatencySamples()==0);
                check("Transparent Tone never renders or saves a partial reset or undo",
                    reads==2 && isolated && matches && !effect.processingFailed() && !baseline->processingFailed());
                pressNeutral();
                juce::MemoryBlock flat;
                effect.getStateInformation(flat);
                effect.setStateInformation(flat.getData(),int(flat.getSize()));
                pressNeutral();
                check("Reloading even an identical flat preset prevents stale Tone undo",
                    effect.stateWasAccepted() && effect.settings()==Targets{} && buttonShows(clearTitle)
                    && neutral && !neutral->isEnabled());
                effect.setParameterPlain("body",.234f);
                const auto bodyOnly = effect.settings();
                pressNeutral(); pressNeutral();
                check("Tone restores the most recent reset instead of an earlier curve",
                    bodyOnly!=prior && effect.settings()==bodyOnly && buttonShows(clearTitle));
                pressNeutral();
                auto* fader = dynamic_cast<juce::Slider*>(find(find,*panel,"warmth"));
                check("Clicking Undo while typing commits the value without also invoking Reset",
                    neutral && fader && buttonShows(undoTitle) && editor_test::typeThenClick(*fader,"25%",*neutral)
                    && effect.settings()[0]==.25f && buttonShows(clearTitle));
                check("The next distinct click can reset the typed value and undo it",
                    neutral && editor_test::click(*neutral) && buttonShows(undoTitle) && effect.settings()==Targets{}
                    && editor_test::click(*neutral) && effect.settings()[0]==.25f && buttonShows(clearTitle));
                pressNeutral();
            }
            auto* curve=find(find,*panel,"toneCurve");bool curveLive=false,curveReset=false;
            if(curve){
                const auto area=curve->getLocalBounds().toFloat().withTrimmedLeft(46).withTrimmedRight(14).withTrimmedTop(26).withTrimmedBottom(20);
                const auto marker=[&]{const float x=area.getX()+float(std::log(180./20)/std::log(20000./20))*area.getWidth();const double response=effect.targetResponseDb(180)-effect.targetHeadroomDb();return juce::Point<float>(x,area.getBottom()-float((response+18)/36)*area.getHeight());};
                const auto time=juce::Time::getCurrentTime();auto down=marker();
                const auto event=[&](juce::Point<float> p,int clicks,bool dragged,bool fine=false){return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),p,juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier | (fine ? juce::ModifierKeys::shiftModifier : 0)),1,0,0,0,0,curve,curve,time,down,time,clicks,dragged);};
                curve->mouseDown(event(down,1,false));curve->mouseDrag(event(down.translated(0,-2),1,true));
                auto* warmth=dynamic_cast<juce::Slider*>(find(find,*panel,"warmth"));curveLive=warmth&&effect.settings()[0]>0&&std::abs(warmth->getValue()-effect.settings()[0])<.0011;
                const auto coarse = effect.settings()[0];
                curve->mouseDrag(event(down.translated(0,-2),1,true,true));
                const bool enteredFineWithoutJump = effect.settings()[0] == coarse;
                curve->mouseDrag(event(down.translated(0,-4),1,true,true));
                const auto fine = effect.settings()[0];
                curve->mouseDrag(event(down.translated(0,-4),1,true));
                check("Transparent Tone Shift fine adjustment is continuous in both directions",
                    enteredFineWithoutJump && fine > coarse && fine - coarse < coarse * .25f && effect.settings()[0] == fine);
                curve->mouseUp(event(down.translated(0,-4),1,true));
                down=marker();curve->mouseDown(event(down,1,false));curve->mouseUp(event(down,1,false));
                const bool singleClickKeptValue = effect.settings()[0] != 0;
                curve->mouseDown(event(down,2,false));curve->mouseUp(event(down,2,false));
                curve->mouseDoubleClick(event(down,2,false));curveReset=singleClickKeptValue && effect.settings()[0]==0;
            }
            check("Transparent Tone actual curve drag edits same fader parameter before release",curveLive);
            check("Transparent Tone curve marker doubleclick restores its zero target",curveReset);
            check("Moving a curve point ends the pending Tone undo even after it returns to zero",
                neutral && !neutral->isEnabled() && neutral->getButtonText()==juce::String::fromUTF8("全部归零")
                && effect.settings()==TransparentToneProcessor::Settings{});
            if(curve){
                panel->setSize(900,460);
                effect.prepareToPlay(8000,256);
                const auto area=curve->getLocalBounds().toFloat().withTrimmedLeft(46).withTrimmedRight(14).withTrimmedTop(26).withTrimmedBottom(20);
                const float x=area.getX()+float(std::log(3500./20)/std::log(3920./20))*area.getWidth();
                const juce::Point<float> down(x,area.getCentreY());
                const auto drag=[&](juce::Point<float> start, float pixels){
                    const auto time=juce::Time::getCurrentTime();
                    const auto event=[&](float dy){return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                        start.translated(0,dy),juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),
                        1,0,0,0,0,curve,curve,time,start,time,1,dy!=0.f);};
                    curve->mouseDown(event(0));curve->mouseDrag(event(-pixels));curve->mouseUp(event(-pixels));
                };
                drag(down,1);
                const auto first=effect.settings();
                effect.setParameterPlain("brightness",0);
                drag(down,1);
                const auto second=effect.settings();
                check("Transparent Tone overlapping 8 kHz markers both remain editable at minimum width",
                    effect.isPrepared()&&first[2]>0&&first[3]==0&&second[2]==0&&second[3]>0
                    && first[2]<.03f && second[3]<.03f);
                effect.setParameterPlain("air",0);
                drag(down.translated(0,-20),18);
                const auto namedAir = effect.settings();
                // At this rate the two shelf names sit on opposite sides of
                // the same pair of dots, even though their hit circles overlap.
                effect.setParameterPlain("air",0);
                drag(down.translated(0,20),18);
                const auto namedBrightness = effect.settings();
                check("Shelf labels identify the correct high band and 18 pixels preserves fine travel",
                    namedAir[2]==0 && namedAir[3]>.10f && namedAir[3]<.45f
                    && namedBrightness[3]==0 && namedBrightness[2]==namedAir[3]);
                check("Transparent Tone constrained high-band labels snapshot",
                    panel->screenshot(directory.getChildFile("transparent-tone-8k.png")).isEmpty());
                effect.prepareToPlay(48000,256);
            }
            effect.setParameterPlain("extension",.9f);effect.setParameterPlain("weight",.65f);
            effect.setParameterPlain("warmth",.5f);effect.setParameterPlain("body",-.95f);
            effect.setParameterPlain("brightness",-.75f);effect.setParameterPlain("air",.35f);
            panel->revealControl("body");
            panel->setSize(1246,472);
            check("Transparent Tone mixed boost and cut at ordinary drawer size",
                panel->screenshot(directory.getChildFile("transparent-tone-ordinary.png")).isEmpty());
            panel->setSize(900,700);
            check("Transparent Tone hardware curve and explicit pad snapshot",panel->screenshot(directory.getChildFile("transparent-tone.png")).isEmpty());
            panel->removeFromDesktop();
            juce::Viewport viewport;viewport.setBounds(0,0,500,380);viewport.setViewedComponent(panel,false);auto* last=find(find,*panel,"air");if(last)NativeEditorViewport::revealControl(viewport,*panel,last);
            check("Transparent Tone small native viewport reaches last fader",last&&viewport.getViewArea().contains(panel->getLocalArea(last,last->getLocalBounds())));viewport.setViewedComponent(nullptr,false);
        }
    }
    for(bool parallel:{false,true}){
        PluginLibrary library;auto graph=std::make_unique<ProcessGraph>();graph->protection=false;if(parallel)graph->addLane();auto slot=library.builtin("intuitive-tone");auto* tone=slot?dynamic_cast<TransparentToneProcessor*>(slot->processor.get()):nullptr;
        if(tone){tone->setParameterPlain("warmth",.6f);tone->setParameterPlain("body",-.2f);}if(slot)graph->lanes[0]->slots.push_back(std::move(slot));
        juce::String error;const auto scene=graph->session(&error);auto restored=std::make_unique<ProcessGraph>();
        check("Transparent Tone native registry/session retains signed targets",tone&&error.isEmpty()&&restored->loadSession(scene,library).isEmpty()&&!restored->hasMissing()&&juce::JSON::toString(restored->session())==juce::JSON::toString(scene));
        const bool prepared=graph->prepare(48000,256).isEmpty();
        check("Transparent Tone graph zero PDC and recursive history remains unknown",prepared&&graph->pdcLatency==0&&graph->preparedInputHistory().kind==PreparedInputHistory::Kind::unknown);
        auto direct=std::make_unique<TransparentToneProcessor>();direct->setParameterPlain("warmth",.6f);direct->setParameterPlain("body",-.2f);direct->prepareToPlay(48000,256);juce::MidiBuffer midi;double maxError=0;
        if(prepared)for(int block=0;block<40;++block){juce::AudioBuffer<float> expected(2,256);std::array<float,256> l{},r{},ol{},orr{};for(int n=0;n<256;++n){l[size_t(n)]=float(.2*std::sin(.11*(block*256+n)));r[size_t(n)]=-.7f*l[size_t(n)];expected.setSample(0,n,l[size_t(n)]);expected.setSample(1,n,r[size_t(n)]);}direct->processBlock(expected,midi);const float* in[]{l.data(),r.data()};float* out[]{ol.data(),orr.data()};graph->process(in,2,out,2,256);for(int n=0;n<256;++n)maxError=std::max({maxError,std::abs(double(ol[size_t(n)])-expected.getSample(0,n)-(parallel?l[size_t(n)]:0)),std::abs(double(orr[size_t(n)])-expected.getSample(1,n)-(parallel?r[size_t(n)]:0))});}
        check(juce::String("Transparent Tone actual graph matches direct PCM: ")+(parallel?"parallel":"serial"),prepared&&maxError<2e-6&&!graph->hasPluginFailure());
        graph->release();if(!parallel){
            check("Transparent Tone global8x prepares actual384k",graph->setOversamplingFactor(8).isEmpty()&&graph->prepare(48000,256).isEmpty()&&tone&&tone->preparedSampleRate()==384000);graph->release();
            for(bool empty:{false,true}){auto damaged=scene.clone();juce::MemoryBlock bad;if(!empty)bad.setSize(4,true);const auto encoded=bad.toBase64Encoding();damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state",encoded);auto missing=std::make_unique<ProcessGraph>();check("Transparent Tone invalid required state stays missing and original is retained",missing->loadSession(damaged,library).isEmpty()&&missing->hasMissing()&&missing->session()["lanes"][0]["slots"][0]["state"].toString()==encoded);}
        }
    }
    for(bool master:{false,true}){
        PluginLibrary library;auto graph=std::make_unique<ProcessGraph>();graph->protection=false;auto slot=library.builtin("intuitive-tone");auto* tone=slot?dynamic_cast<TransparentToneProcessor*>(slot->processor.get()):nullptr;if(slot)(master?graph->master.slots:graph->lanes[0]->slots).push_back(std::move(slot));const bool prepared=graph->prepare(48000,256).isEmpty();
        std::array<float,256> l{},r{},ol{},orr{};l.back()=std::numeric_limits<float>::infinity();const float* in[]{l.data(),r.data()};float* out[]{ol.data(),orr.data()};
        // The outer graph sanitizes nonfinite source PCM. Exercise processor
        // containment directly, then confirm the actual graph observes its latch.
        juce::AudioBuffer<float> bad(2,256);bad.clear();bad.setSample(1,255,std::numeric_limits<float>::infinity());juce::MidiBuffer midi;if(tone)tone->processBlock(bad,midi);if(prepared)graph->process(in,2,out,2,256);
        check(juce::String("Transparent Tone graph observes sticky fault: ")+(master?"MASTER":"lane"),prepared&&tone&&tone->processingFailed()&&bad.getMagnitude(0,256)==0&&graph->hasPluginFailure()&&graph->pluginFailure()=="Transparent tone audio processing failed.");
        if(tone)tone->reset();check("Transparent Tone reset cannot hide fault",graph->hasPluginFailure());graph->release();check("Transparent Tone fresh graph prepare rearms",graph->prepare(48000,256).isEmpty()&&!graph->hasPluginFailure());
    }
}
}
