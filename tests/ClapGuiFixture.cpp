// Owned Win32 GUI fixture: real child HWND, no audio device or external plugin.
#define NOMINMAX
#include <windows.h>
#include <clap/clap.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/gui.h>
#include <clap/ext/state.h>
#include <clap/ext/thread-check.h>
#include <atomic>
#include <cmath>
#include <cstring>

namespace
{
const char* features[]{CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,"org.aura.fixture.native-gui","AURA Native GUI Fixture",
    "AURA","","","","1.0","Real physical-pixel Win32 child",features};
struct Fixture;
Fixture* instance = nullptr; // Test exports are called only while this owned instance exists.
std::atomic<uint32_t> creates{0}, destroys{0}, scaleCalls{0}, setSizeCalls{0};
std::atomic<uint64_t> audioResize{0};
std::atomic<bool> audioResizeAccepted{false};
struct Fixture
{
    clap_plugin_t plugin{};
    const clap_host_t* host;
    const clap_host_gui_t* hostGui = nullptr;
    const clap_host_thread_check_t* threads = nullptr;
    HWND window = nullptr;
    std::atomic<uint32_t> width{600},height{400};
    double scale = 1;
    bool created = false;
    static Fixture& self(const clap_plugin_t* p) { return *static_cast<Fixture*>(p->plugin_data); }
    void apply() { if (window) SetWindowPos(window,nullptr,0,0,int(width.load()),int(height.load()),SWP_NOZORDER|SWP_NOACTIVATE); }
    explicit Fixture(const clap_host_t* h) : host(h)
    {
        plugin={&descriptor,this,
            [](const clap_plugin_t* p)->bool { auto& f=self(p); f.hostGui=static_cast<const clap_host_gui_t*>(f.host->get_extension(f.host,CLAP_EXT_GUI));
                f.threads=static_cast<const clap_host_thread_check_t*>(f.host->get_extension(f.host,CLAP_EXT_THREAD_CHECK)); return true; },
            [](const clap_plugin_t* p) { auto* f=&self(p); if(f->window) DestroyWindow(f->window); instance=nullptr; delete f; },
            [](const clap_plugin_t*,double,uint32_t,uint32_t)->bool { return true; },
            [](const clap_plugin_t*){},[](const clap_plugin_t*)->bool{return true;},[](const clap_plugin_t*){},[](const clap_plugin_t*){},
            [](const clap_plugin_t* p,const clap_process_t* process)->clap_process_status {
                auto& f=self(p); const auto resize=audioResize.exchange(0);
                if(resize && f.hostGui){const auto w=uint32_t(resize>>32),h=uint32_t(resize);
                    const bool accepted=f.hostGui->request_resize(f.host,w,h);audioResizeAccepted=accepted;
                    if(accepted){f.width=w;f.height=h;f.host->request_callback(f.host);}}
                for(uint32_t c=0;c<2;++c) for(uint32_t n=0;n<process->frames_count;++n)
                    process->audio_outputs[0].data32[c][n]=process->audio_inputs[0].data32[c][n]; return CLAP_PROCESS_CONTINUE; },
            extension,[](const clap_plugin_t* p){self(p).apply();}};
        instance=this;
    }
    static const void* extension(const clap_plugin_t*,const char* id)
    {
        static const clap_plugin_audio_ports_t ports{
            [](const clap_plugin_t*,bool)->uint32_t{return 1;},
            [](const clap_plugin_t*,uint32_t index,bool input,clap_audio_port_info_t* info)->bool {
                if(index)return false; *info={}; info->id=input?1:2; std::memcpy(info->name,"Main",5);
                info->flags=CLAP_AUDIO_PORT_IS_MAIN; info->channel_count=2; info->port_type=CLAP_PORT_STEREO;
                info->in_place_pair=CLAP_INVALID_ID; return true; }};
        // This controlled effect has no persistent DSP controls. A fixed
        // version token lets real graph/session workers attest state support
        // without changing its GUI, resize requests or unity audio behavior.
        static const clap_plugin_state_t state{
            [](const clap_plugin_t*, const clap_ostream_t* stream)->bool {
                const uint32_t token = 0x41554731;
                return stream && stream->write(stream, &token, sizeof(token)) == sizeof(token); },
            [](const clap_plugin_t*, const clap_istream_t* stream)->bool {
                uint32_t token = 0;
                return stream && stream->read(stream, &token, sizeof(token)) == sizeof(token) && token == 0x41554731; }};
        static const clap_plugin_gui_t gui{
            [](const clap_plugin_t*,const char* api,bool floating)->bool{return !floating && api && std::strcmp(api,CLAP_WINDOW_API_WIN32)==0;},
            [](const clap_plugin_t*,const char** api,bool* floating)->bool{*api=CLAP_WINDOW_API_WIN32;*floating=false;return true;},
            [](const clap_plugin_t* p,const char* api,bool floating)->bool {
                auto& f=self(p); if(f.created || floating || std::strcmp(api,CLAP_WINDOW_API_WIN32))return false;
                f.created=true;f.width=600;f.height=400;++creates;return true; },
            [](const clap_plugin_t* p){auto& f=self(p);if(f.created){if(f.window)DestroyWindow(f.window);f.window=nullptr;f.created=false;++destroys;}},
            [](const clap_plugin_t* p,double scale)->bool{auto& f=self(p);if(!std::isfinite(scale)||scale<=0)return false;
                f.scale=scale;f.width=uint32_t(std::lround(600*scale));f.height=uint32_t(std::lround(400*scale));++scaleCalls;f.apply();return true;},
            [](const clap_plugin_t* p,uint32_t* w,uint32_t* h)->bool{auto& f=self(p);*w=f.width;*h=f.height;return f.created;},
            [](const clap_plugin_t*)->bool{return false;},
            [](const clap_plugin_t*,clap_gui_resize_hints_t* hints)->bool{*hints={};return true;},
            [](const clap_plugin_t*,uint32_t*,uint32_t*)->bool{return false;},
            [](const clap_plugin_t* p,uint32_t w,uint32_t h)->bool{auto& f=self(p);++setSizeCalls;f.width=w;f.height=h;f.apply();return w>0&&h>0;},
            [](const clap_plugin_t* p,const clap_window_t* parent)->bool {
                auto& f=self(p);if(!f.created || f.window || std::strcmp(parent->api,CLAP_WINDOW_API_WIN32))return false;
                f.window=CreateWindowExW(0,L"STATIC",L"AURA native CLAP GUI fixture",WS_CHILD|SS_CENTER,0,0,int(f.width.load()),int(f.height.load()),
                    static_cast<HWND>(parent->win32),nullptr,GetModuleHandleW(nullptr),nullptr);return f.window!=nullptr;},
            [](const clap_plugin_t*,const clap_window_t*)->bool{return false;},[](const clap_plugin_t*,const char*){},
            [](const clap_plugin_t* p)->bool{auto& f=self(p);if(!f.window)return false;ShowWindow(f.window,SW_SHOWNA);return true;},
            [](const clap_plugin_t* p)->bool{auto& f=self(p);if(f.window)ShowWindow(f.window,SW_HIDE);return true;}};
        if(!std::strcmp(id,CLAP_EXT_AUDIO_PORTS))return &ports;
        if(!std::strcmp(id,CLAP_EXT_GUI))return &gui;
        if(!std::strcmp(id,CLAP_EXT_STATE))return &state;
        return nullptr;
    }
};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t*)->uint32_t{return 1;},
    [](const clap_plugin_factory_t*,uint32_t index)->const clap_plugin_descriptor_t*{return index?nullptr:&descriptor;},
    [](const clap_plugin_factory_t*,const clap_host_t* host,const char* id)->const clap_plugin_t*{
        return std::strcmp(id,descriptor.id)?nullptr:&(new Fixture(host))->plugin;}};
}
extern "C" CLAP_EXPORT bool AuraGuiRequest(uint32_t width,uint32_t height)
{
    auto* f=instance; if(!f || !f->hostGui)return false;
    const bool accepted=f->hostGui->request_resize(f->host,width,height);
    if(accepted){f->width=width;f->height=height;
        if(f->threads && f->threads->is_main_thread(f->host))f->apply();else f->host->request_callback(f->host);}
    return accepted;
}
extern "C" CLAP_EXPORT uintptr_t AuraGuiWindow(){return instance?reinterpret_cast<uintptr_t>(instance->window):0;}
extern "C" CLAP_EXPORT double AuraGuiScale(){return instance?instance->scale:0;}
extern "C" CLAP_EXPORT void AuraGuiArmAudioResize(uint32_t width,uint32_t height){audioResizeAccepted=false;audioResize=(uint64_t(width)<<32)|height;}
extern "C" CLAP_EXPORT bool AuraGuiAudioResizeAccepted(){return audioResizeAccepted.load();}
extern "C" CLAP_EXPORT uint32_t AuraGuiStatistic(uint32_t index){return index==0?creates.load():index==1?destroys.load():index==2?scaleCalls.load():setSizeCalls.load();}
extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{CLAP_VERSION,[](const char*)->bool{return true;},[]{},
    [](const char* id)->const void*{return std::strcmp(id,CLAP_PLUGIN_FACTORY_ID)?nullptr:&factory;}};
