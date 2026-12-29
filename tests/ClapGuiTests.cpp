#include "audio/ClapPlugin.h"
#include <juce_gui_basics/juce_gui_basics.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <thread>
#include <cmath>

namespace aura
{
namespace
{
void pumpNativeMessages(unsigned milliseconds)
{
    const auto until=GetTickCount64()+milliseconds;
    do
    {
        MSG message{};
        while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
        {
            if(message.message==WM_QUIT){PostQuitMessage(int(message.wParam));return;}
            TranslateMessage(&message);DispatchMessageW(&message);
        }
        Sleep(1);
    }while(GetTickCount64()<until);
}
}
juce::var runClapGuiTests(const juce::File& directory)
{
    directory.createDirectory(); juce::Array<juce::var> cases; int failed=0;
    auto check=[&](const char* name,bool passed){auto* c=new juce::DynamicObject();c->setProperty("name",name);
        c->setProperty("passed",passed);cases.add(juce::var(c));failed+=!passed;};
    auto pump=[](auto predicate){const auto until=juce::Time::getMillisecondCounterHiRes()+2000;
        do{if(predicate())return true;pumpNativeMessages(10);}while(juce::Time::getMillisecondCounterHiRes()<until);return predicate();};
    juce::DynamicLibrary library; const bool opened=library.open(AURA_CLAP_GUI_FIXTURE_PATH);
    using Request=bool(*)(uint32_t,uint32_t);using Native=uintptr_t(*)();using Scale=double(*)();using Statistic=uint32_t(*)(uint32_t);
    auto request=reinterpret_cast<Request>(library.getFunction("AuraGuiRequest"));
    auto native=reinterpret_cast<Native>(library.getFunction("AuraGuiWindow"));
    auto scale=reinterpret_cast<Scale>(library.getFunction("AuraGuiScale"));
    auto statistic=reinterpret_cast<Statistic>(library.getFunction("AuraGuiStatistic"));
    auto arm=reinterpret_cast<void(*)(uint32_t,uint32_t)>(library.getFunction("AuraGuiArmAudioResize"));
    auto audioAccepted=reinterpret_cast<bool(*)()>(library.getFunction("AuraGuiAudioResizeAccepted"));
    check("owned real Win32 fixture exports load",opened&&request&&native&&scale&&statistic&&arm&&audioAccepted);
    double actualScale=0;
    if(opened&&request&&native&&scale&&statistic&&arm&&audioAccepted)
    {
        juce::String error;const auto records=ClapPlugin::scan(juce::File(AURA_CLAP_GUI_FIXTURE_PATH),&error);
        check("native GUI fixture scans one effect",records.size()==1&&error.isEmpty());
        auto plugin=records.size()==1?ClapPlugin::create(records[0],error,"org.aura.fixture.native-gui"):nullptr;
        check("native GUI effect creates",plugin!=nullptr&&error.isEmpty());
        if(plugin)
        {
            check("unopened native editor rejects resize",!request(720,480));
            juce::DocumentWindow window("AURA owned CLAP GUI verification",juce::Colour(0xff181d20),juce::DocumentWindow::closeButton);
            window.setUsingNativeTitleBar(true);
            std::unique_ptr<juce::AudioProcessorEditor> editor;
            auto open=[&]{editor.reset(plugin->createEditorAndMakeActive());if(editor){window.setContentNonOwned(editor.get(),true);window.setVisible(true);}return editor!=nullptr;};
            auto close=[&]{window.setVisible(false);window.clearContentComponent();if(editor){plugin->editorBeingDeleted(editor.get());editor.reset();}};
            check("native editor attaches actual HWND",open()&&pump([&]{return native()!=0;}));
            if(editor&&native())
            {
                auto physical=[&](uint32_t width,uint32_t height){RECT child{},parent{};auto hwnd=reinterpret_cast<HWND>(native());
                    return hwnd&&GetClientRect(hwnd,&child)&&GetClientRect(GetParent(hwnd),&parent)
                        &&child.right==LONG(width)&&child.bottom==LONG(height)&&parent.right==LONG(width)&&parent.bottom==LONG(height);};
                actualScale=editor->getPeer()->getPlatformScaleFactor();
                check("plugin receives actual peer DPI scale",std::abs(scale()-actualScale)<1e-9&&statistic(2)>0);
                check("initial child and native parent physical sizes agree",pump([&]{return physical(uint32_t(std::lround(600*scale())),uint32_t(std::lround(400*scale())));}));
                check("plugin-initiated main-thread resize accepted",request(720,480)&&pump([&]{return physical(720,480);}));
                check("physical resize maps to logical editor dimensions",std::abs(editor->getWidth()*actualScale-720)<=actualScale
                    &&std::abs(editor->getHeight()*actualScale-480)<=actualScale);
                for (const auto fractional : {1.25, 1.5})
                {
                    // Only this owned peer is overridden; the OS display configuration is untouched.
                    editor->getPeer()->setCustomPlatformScaleFactor(fractional);
                    check("owned peer fractional scale reaches plugin",pump([&]{return std::abs(scale()-fractional)<1e-9;}));
                    check("fractional scale preserves exact native natural size",pump([&]{return physical(uint32_t(std::lround(600*fractional)),uint32_t(std::lround(400*fractional)));}));
                    check("fractional peer accepts odd physical resize",request(803,523)&&pump([&]{return physical(803,523);}));
                    check("fractional physical size rounds logical bounds outward",editor->getWidth()==int(std::ceil(803/fractional))
                        &&editor->getHeight()==int(std::ceil(523/fractional)));
                }
                bool accepted=false;std::thread background([&]{accepted=request(801,521);});background.join();
                check("odd physical dimensions from background request fulfilled",accepted&&pump([&]{return physical(801,521);}));
                plugin->prepareToPlay(48000,256);arm(777,513);
                bool pcm=true;std::thread audio([&]{juce::AudioBuffer<float> buffer(2,256);juce::MidiBuffer midi;
                    for(int channel=0;channel<2;++channel)for(int n=0;n<256;++n)buffer.setSample(channel,n,channel?.25f:.125f);
                    plugin->processBlock(buffer,midi);
                    for(int channel=0;channel<2;++channel)for(int n=0;n<256;++n)pcm&=buffer.getSample(channel,n)==(channel?.25f:.125f);});audio.join();
                check("resize inside plugin audio process preserves exact PCM",pcm&&!plugin->activationFailed()&&audioAccepted());
                check("audio-thread GUI request eventually matches physical HWND",pump([&]{return physical(777,513);}));
                plugin->releaseResources();
                check("zero and excessive dimensions rejected",!request(0,520)&&!request(800,0)&&!request(4097,520)&&!request(800,4097));
                window.setVisible(false);
                check("hidden editor rejects resize",!request(900,600));window.setVisible(true);
                pump([&]{return window.isShowing();});
                bool pending=false;std::thread queued([&]{pending=request(900,600);});queued.join();
                const auto destroyedBefore=statistic(1);close();
                check("closing editor destroys owned native child once",native()==0&&statistic(1)==destroyedBefore+1);
                check("closed editor refuses resize",!request(900,600));
                check("reopened editor starts at fresh natural size",pending&&open()&&pump([&]{return physical(uint32_t(std::lround(600*scale())),uint32_t(std::lround(400*scale())));}));
                pumpNativeMessages(100);
                check("old pending resize cannot change reopened editor",pump([&]{return native()!=0;})
                    &&physical(uint32_t(std::lround(600*scale())),uint32_t(std::lround(400*scale()))));
            }
            close();check("native GUI creates and destroys balance",statistic(0)==statistic(1));
        }
    }
    auto* result=new juce::DynamicObject();result->setProperty("cases",juce::var(cases));result->setProperty("count",cases.size());
    result->setProperty("failed",failed);result->setProperty("peerScale",actualScale);result->setProperty("audioStreamsStarted",false);
    result->setProperty("ownedPeerScaleOverrides","1.25, 1.5");
    result->setProperty("claimLimit","Owned native Win32 GUI fixture at current display scale plus owned-peer fractional overrides; no real monitor transition, third-party plugin or physical audio qualification.");return juce::var(result);
}
}
