#pragma once
#include "audio/IntuitiveProcessor.h"
#include "audio/PluginLibrary.h"
#include "ui/IntuitiveEditor.h"
#include "ui/NativeEditorViewport.h"
#include <array>
#include <bit>
#include <limits>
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
void runIntuitiveChecks(Check&& check,const juce::File& directory)
{
    const auto find=[](auto&& self,juce::Component& root,const juce::String& id)->juce::Component*{
        if(root.getComponentID()==id)return &root;for(auto* c:root.getChildren())if(auto* found=self(self,*c,id))return found;return nullptr;
    };
    auto effectOwner=std::make_unique<IntuitiveProcessor>();auto& effect=*effectOwner;effect.prepareToPlay(48000,256);juce::MidiBuffer midi;
    const int fixedLatency=effect.getLatencySamples();
    check("Voicing real4x colour prepares with fixed positive latency",effect.isPrepared()&&fixedLatency>0&&fixedLatency<4096);
    juce::AudioBuffer<float> audio(2,256);std::array<std::vector<float>,2> original,rendered;
    for(int block=0;block<24;++block){for(int c=0;c<2;++c)for(int n=0;n<256;++n){const int i=block*256+n;const float v=i%43==0?-0.f:float(.2*std::sin(.13*i)*(c?-.6:1));audio.setSample(c,n,v);original[size_t(c)].push_back(v);}effect.processBlock(audio,midi);for(int c=0;c<2;++c)for(int n=0;n<256;++n)rendered[size_t(c)].push_back(audio.getSample(c,n));}
    bool identical=true;
    for(int c=0;c<2;++c)for(size_t i=0;i<rendered[size_t(c)].size();++i){const float expected=i<size_t(fixedLatency)?0:original[size_t(c)][i-size_t(fixedLatency)];identical &= std::bit_cast<uint32_t>(expected)==std::bit_cast<uint32_t>(rendered[size_t(c)][i]);}
    check("Voicing all-neutral full processor is exact delayed identity including signed zero",identical&&!effect.processingFailed());
    bool allSet=true,stable=true;
    for(const auto& d:IntuitiveKernel::descriptors()){allSet &= effect.setParameterPlain(d.id,.473f);audio.clear();effect.processBlock(audio,midi);stable &= effect.getLatencySamples()==fixedLatency&&!effect.processingFailed();}
    check("Voicing all48 real live targets preserve latency and processing health",allSet&&stable);
    juce::MemoryBlock state;effect.getStateInformation(state);auto recallOwner=std::make_unique<IntuitiveProcessor>();auto& recall=*recallOwner;recall.setStateInformation(state.getData(),int(state.getSize()));juce::MemoryBlock saved;recall.getStateInformation(saved);
    check("Voicing full196byte target state roundtrip",state.getSize()==196&&effect.stateSaveSucceeded()&&recall.stateWasAccepted()&&saved==state);
    const auto savedTargets=effect.settings();auto bad=state;static_cast<uint8_t*>(bad.getData())[195]=0x7f;effect.setStateInformation(bad.getData(),int(bad.getSize()));
    check("Voicing corrupt last state target is rejected atomically",!effect.stateWasAccepted()&&effect.settings()==savedTargets);
    check("Voicing invalid plain setters keep valid targets",!effect.setParameterPlain("width",1.001f)&&!effect.setParameterPlain("missing",.5f)&&!effect.setParameterPlain("air",std::numeric_limits<float>::quiet_NaN())&&effect.settings()==savedTargets);
    {
        auto aOwner=std::make_unique<IntuitiveProcessor>(),bOwner=std::make_unique<IntuitiveProcessor>();auto& a=*aOwner;auto& b=*bOwner;for(auto* p:{&a,&b}){p->setParameterPlain("warmth",.6f);p->setParameterPlain("width",.4f);p->setParameterPlain("ambience",.35f);p->prepareToPlay(48000,8192);}
        std::array<std::vector<float>,2> x,y;
        for(int c=0;c<2;++c){x[size_t(c)].resize(24000);for(size_t n=0;n<x[size_t(c)].size();++n)x[size_t(c)][n]=float(.17*std::sin(.08*n)+.07*std::sin((c?.31:.23)*n));}y=x;const auto raw=x;
        const auto run=[&](IntuitiveProcessor& p,auto& out,int block){for(size_t pos=0;pos<out[0].size();pos+=size_t(block)){const int count=int(std::min(size_t(block),out[0].size()-pos));juce::AudioBuffer<float> piece(2,count);for(int c=0;c<2;++c)piece.copyFrom(c,0,out[size_t(c)].data()+pos,count);p.processBlock(piece,midi);for(int c=0;c<2;++c)std::copy_n(piece.getReadPointer(c),count,out[size_t(c)].data()+pos);}};
        run(a,x,512);run(b,y,113);double error=0,change=0;bool finite=true;
        for(int c=0;c<2;++c)for(size_t n=0;n<x[size_t(c)].size();++n){finite &= std::isfinite(x[size_t(c)][n])&&std::isfinite(y[size_t(c)][n]);error=std::max(error,std::abs(double(x[size_t(c)][n])-y[size_t(c)][n]));if(n>size_t(a.getLatencySamples()))change=std::max(change,std::abs(double(x[size_t(c)][n])-raw[size_t(c)][n-size_t(a.getLatencySamples())]));}
        check("Voicing real colour-plus-spatial PCM changes delayed original and stays partition-continuous",finite&&!a.processingFailed()&&!b.processingFailed()&&change>.001&&error<2e-6);
    }
    {
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());auto* panel=dynamic_cast<IntuitiveEditor*>(editor.get());
        check("Voicing opens dedicated analog machine rather than generic parameter dump",panel&&editor->getWidth()>=800);
        if(panel){
            // contains() requires a real peer: detached component trees cannot
            // receive an actual single mouse click. Test process owns a private desktop.
            panel->addToDesktop(juce::ComponentPeer::windowIsTemporary);
            panel->setVisible(true);
            check("Voicing numerical interaction uses a native editor peer",panel->isShowing()&&panel->getPeer()!=nullptr);
            const auto get=[&](const juce::String& id){return find(find,*panel,id);};
            auto* neutral=dynamic_cast<juce::TextButton*>(get("voicingNeutral"));auto* search=dynamic_cast<juce::TextEditor*>(get("voicingSearch"));
            check("Voicing common bank starts with eight requested controls",panel->selectedBank()==0&&get("depth")&&get("ambience")&&get("depth")->isShowing()==get("ambience")->isShowing());
            for(int bank=0;bank<6;++bank){
                auto* button=dynamic_cast<juce::TextButton*>(get("voicingBank"+juce::String(bank)));if(button&&button->onClick)button->onClick();
                int visible=0;bool layout=true,live=true,reset=true,entry=true,singleClickEntry=true;
                for(size_t i=0;i<48;++i){const auto& d=IntuitiveKernel::descriptors()[i];auto* slider=dynamic_cast<juce::Slider*>(get(d.id));if(!slider){layout=false;continue;}auto* knob=slider->getParentComponent();if(slider->isVisible()&&knob&&knob->isVisible())++visible;if(d.bank!=bank)continue;
                    layout &= knob&&panel->getLocalBounds().contains(panel->getLocalArea(slider,slider->getLocalBounds()))
                        && slider->getSliderStyle()==juce::Slider::LinearVertical && slider->getWidth()<100 && slider->getHeight()>240;
                    slider->setValue(.317,juce::sendNotificationSync);live &= std::abs(effect.settings()[i]-.317f)<.0011;
                    entry &= std::abs(slider->getValueFromText("-42.5%")+.425)<1e-6&&std::abs(slider->getValueFromText("nan")-slider->getValue())<1e-6&&std::abs(slider->getValueFromText("100.1%")-slider->getValue())<1e-6;
                    juce::Label* valueLabel=nullptr;
                    for(auto* child:slider->getChildren())if(auto* label=dynamic_cast<juce::Label*>(child))valueLabel=label;
                    if(valueLabel){
                        const auto now=juce::Time::getCurrentTime();const auto point=valueLabel->getLocalBounds().getCentre().toFloat();
                        const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(),1,0,0,0,0,valueLabel,valueLabel,now,point,now,1,false);
                        static_cast<juce::Component*>(valueLabel)->mouseUp(click);
                        auto* input=valueLabel->getCurrentTextEditor();singleClickEntry &= input!=nullptr;
                        if(input){
                            input->setText("-42.5%",false);input->keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
#if JUCE_WINDOWS
                            const auto deadline=GetTickCount64()+250;
                            while(valueLabel->isBeingEdited()&&GetTickCount64()<deadline){MSG message;while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){TranslateMessage(&message);DispatchMessageW(&message);}if(valueLabel->isBeingEdited())Sleep(1);}
#else
                            valueLabel->hideEditor(false);
#endif
                            singleClickEntry &= !valueLabel->isBeingEdited()&&std::abs(slider->getValue()+.425)<.0011&&std::abs(effect.settings()[i]+.425f)<.0011;
                        }
                    }else singleClickEntry=false;
                    const auto time=juce::Time::getCurrentTime();const juce::Point<float> point(float(slider->getWidth())*.5f,60);
                    const juce::MouseEvent event(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,slider,slider,time,point,time,2,false);
                    slider->mouseDoubleClick(event);reset &= slider->isDoubleClickReturnEnabled()&&slider->getDoubleClickReturnValue()==0&&effect.settings()[i]==0;
                }
                check("Voicing bank"+juce::String(bank)+" shows exactly eight reachable real controls",button&&panel->selectedBank()==bank&&visible==8&&layout);
                check("Voicing bank"+juce::String(bank)+" live values strict percent entry and actual doubleclick defaults",live&&reset&&entry);
                check("Voicing bank"+juce::String(bank)+" actual single-click value editor Return commits all eight faders",singleClickEntry);
            }
            if(auto* slider=dynamic_cast<juce::Slider*>(get("warmth"))){panel->showBank(0);slider->setValue(.2,juce::sendNotificationSync);const auto time=juce::Time::getCurrentTime();const juce::Point<float> down(float(slider->getWidth())/2,60);const auto event=[&](juce::Point<float> p,bool drag){return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),p,juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,slider,slider,time,down,time,1,drag);};slider->mouseDown(event(down,false));slider->mouseDrag(event(down.translated(0,-30),true));check("Voicing actual hardware-knob drag publishes before mouseUp",effect.settings()[3]>.2f&&std::abs(effect.settings()[3]-slider->getValue())<.0011);slider->mouseUp(event(down.translated(0,-30),true));}
            bool searchable=search!=nullptr;
            if(search){for(const auto& term:std::array<const char*,3>{"温暖","HEIGHT","PRaT"}){search->setText(juce::String::fromUTF8(term),false);if(search->onTextChange)search->onTextChange();if(search->onReturnKey)search->onReturnKey();const int expected=juce::String(term)=="HEIGHT"?3:juce::String(term)=="PRaT"?5:0;searchable &= panel->selectedBank()==expected;}search->setText({},false);if(search->onTextChange)search->onTextChange();}
            check("Voicing bilingual search Enter reveals Chinese and English target bank",searchable);
            for(const auto& d:IntuitiveKernel::descriptors())effect.setParameterPlain(d.id,.62f);if(neutral&&neutral->onClick)neutral->onClick();
            check("Voicing one neutral button returns all48 targets to0",neutral&&effect.settings()==IntuitiveKernel::Settings{});
            panel->showBank(0);effect.setParameterPlain("warmth",.32f);effect.setParameterPlain("width",.25f);effect.setParameterPlain("detail",.18f);
            check("Voicing native common panel renders hardware and live pixel values",panel->screenshot(directory.getChildFile("intuitive-common.png")).isEmpty());
            panel->showBank(3);check("Voicing native stage panel renders eight spatial controls",panel->screenshot(directory.getChildFile("intuitive-stage.png")).isEmpty());
            const auto oldSkin=hifi::currentSkin();hifi::setSkin(hifi::Skin::modern);panel->showBank(0);check("Voicing modern skin native rendering",panel->screenshot(directory.getChildFile("intuitive-modern.png")).isEmpty());hifi::setSkin(oldSkin);
            panel->removeFromDesktop();
            juce::Viewport viewport;viewport.setBounds(0,0,560,380);viewport.setViewedComponent(panel,false);viewport.setViewPosition(0,0);panel->showBank(5);
            NativeEditorViewport::fitOwnedEditor(*panel, {viewport.getWidth(), viewport.getHeight()}, viewport.getScrollBarThickness());
            auto* last=get("prat");if(last)NativeEditorViewport::revealControl(viewport,*panel,last);
            check("Voicing small-screen native viewport reaches lower controls",last&&viewport.getViewArea().contains(panel->getLocalArea(last,last->getLocalBounds())));viewport.setViewedComponent(nullptr,false);
        }
    }
    for(bool parallel:{false,true}){
        PluginLibrary library;auto graphOwner=std::make_unique<ProcessGraph>();auto& graph=*graphOwner;graph.protection=false;if(parallel)graph.addLane();auto slot=library.builtin("intuitive-voicing");auto* voicing=dynamic_cast<IntuitiveProcessor*>(slot->processor.get());if(voicing){voicing->setParameterPlain("warmth",.4f);voicing->setParameterPlain("depth",.3f);}graph.lanes[0]->slots.push_back(std::move(slot));
        juce::String error;const auto scene=graph.session(&error);auto restoredOwner=std::make_unique<ProcessGraph>();auto& restored=*restoredOwner;
        check("Voicing serial/parallel graph retains all target state",voicing&&error.isEmpty()&&restored.loadSession(scene,library).isEmpty()&&!restored.hasMissing()&&juce::JSON::toString(restored.session())==juce::JSON::toString(scene));
        const bool prepared=graph.prepare(48000,256).isEmpty();
        check("Voicing graph reports fixed PDC and unknown recursive history",prepared&&voicing&&graph.pdcLatency==voicing->getLatencySamples()&&graph.preparedInputHistory().kind==PreparedInputHistory::Kind::unknown);
        auto directOwner=std::make_unique<IntuitiveProcessor>();auto& direct=*directOwner;direct.setParameterPlain("warmth",.4f);direct.setParameterPlain("depth",.3f);direct.prepareToPlay(48000,256);Delay alignedDry;alignedDry.prepare(direct.getLatencySamples());double pcmError=0;
        if(prepared)for(int block=0;block<48;++block){juce::AudioBuffer<float> expected(2,256),dry(2,256);std::array<float,256> l{},r{},ol{},orr{};for(int n=0;n<256;++n){l[size_t(n)]=float(.17*std::sin(.11*(block*256+n)));r[size_t(n)]=-.6f*l[size_t(n)];expected.setSample(0,n,l[size_t(n)]);expected.setSample(1,n,r[size_t(n)]);}dry.makeCopyOf(expected);direct.processBlock(expected,midi);alignedDry.process(dry,256);const float* in[]{l.data(),r.data()};float* out[]{ol.data(),orr.data()};graph.process(in,2,out,2,256);for(int n=0;n<256;++n)pcmError=std::max({pcmError,std::abs(double(ol[size_t(n)])-expected.getSample(0,n)-(parallel?dry.getSample(0,n):0)),std::abs(double(orr[size_t(n)])-expected.getSample(1,n)-(parallel?dry.getSample(1,n):0))});}
        check(juce::String("Voicing real ")+(parallel?"parallel PDC-aligned dry send":"serial")+" matches direct processor PCM",prepared&&pcmError<2e-6&&!graph.hasPluginFailure());
        graph.release();if(!parallel){check("Voicing global8x supports actual384k preparation",graph.setOversamplingFactor(8).isEmpty()&&graph.prepare(48000,256).isEmpty()&&voicing&&voicing->preparedSampleRate()==384000);graph.release();
            auto damaged=scene.clone();damaged["lanes"][0]["slots"][0].getDynamicObject()->removeProperty("state");auto missingOwner=std::make_unique<ProcessGraph>();auto& missing=*missingOwner;
            check("Voicing absent required state is rejected by existing document schema",missing.loadSession(damaged,library)=="Invalid plugin state.");
            for(const bool empty:{false,true}){
                damaged=scene.clone();juce::MemoryBlock invalid;if(!empty)invalid.setSize(4,true);const auto encoded=invalid.toBase64Encoding();damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state",encoded);
                auto retained=std::make_unique<ProcessGraph>();check(juce::String("Voicing mandatory ")+(empty?"empty":"corrupt")+" state remains missing and preserved",retained->loadSession(damaged,library).isEmpty()&&retained->hasMissing()&&retained->session()["lanes"][0]["slots"][0]["state"].toString()==encoded);
            }
        }
    }
    for(bool master:{false,true}){
        PluginLibrary library;auto graphOwner=std::make_unique<ProcessGraph>();auto& graph=*graphOwner;graph.protection=false;auto slot=library.builtin("intuitive-voicing");auto* voicing=dynamic_cast<IntuitiveProcessor*>(slot->processor.get());if(voicing)voicing->setParameterPlain("warmth",1);(master?graph.master.slots:graph.lanes[0]->slots).push_back(std::move(slot));const bool prepared=graph.prepare(48000,256).isEmpty();
        std::array<float,256> l{},r{},ol{},orr{};l.back()=r.back()=std::numeric_limits<float>::max()/2;const float* in[]{l.data(),r.data()};float* out[]{ol.data(),orr.data()};if(prepared)graph.process(in,2,out,2,256);
        check(juce::String("Voicing actual graph finite-extreme containment: ")+(master?"MASTER":"lane"),prepared&&graph.hasPluginFailure()&&graph.pluginFailure()=="Intuitive voicing audio processing failed.");
        if(voicing)voicing->reset();check("Voicing reset does not clear graph fault",graph.hasPluginFailure());graph.release();check("Voicing fresh graph prepare rearms after fault",graph.prepare(48000,256).isEmpty()&&!graph.hasPluginFailure());
    }
    effect.prepareToPlay(48000,256);audio.clear();audio.setSample(1,255,std::numeric_limits<float>::infinity());effect.processBlock(audio,midi);effect.reset();effect.setStateInformation(state.getData(),int(state.getSize()));
    check("Voicing invalid block fully zero and fault sticks through reset/restore",effect.processingFailed()&&audio.getMagnitude(0,256)==0&&effect.stateWasAccepted());effect.releaseResources();effect.prepareToPlay(0,256);check("Voicing release invalid prepare cannot hide prior fault",effect.processingFailed()&&!effect.isPrepared());effect.prepareToPlay(48000,256);check("Voicing only valid fresh preparation clears fault",effect.isPrepared()&&!effect.processingFailed());
}
}
