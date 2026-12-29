#include "audio/IntuitiveKernel.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numbers>
#include <set>
#include <sstream>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
    using K=aura::IntuitiveKernel; using S=K::Settings;
    struct Case { std::string name; bool passed; double metric; };
    std::vector<Case> cases;
    const auto check=[&](std::string n,bool ok,double metric=0){ cases.push_back({std::move(n),ok,metric}); };
    using Stereo=std::array<std::vector<float>,2>;
    const auto signal=[](size_t size,double rate) {
        Stereo x{std::vector<float>(size),std::vector<float>(size)};
        uint32_t noise=0x9571234u;
        for(size_t n=0;n<size;++n) {
            noise=noise*1664525u+1013904223u;
            const double t=double(n)/rate, envelope=(n%2400<180?1.:.12)*(n<size/2?1.:.3);
            const double common=.11*std::sin(6.283185307179586*73*t)+.075*std::sin(6.283185307179586*1100*t);
            const double side=.045*std::sin(6.283185307179586*713*t)+.025*std::sin(6.283185307179586*7300*t);
            const double hiss=(double(noise)/4294967296.-.5)*.013;
            x[0][n]=float(envelope*(common+side+hiss));
            x[1][n]=float(envelope*(common-side+hiss*.7));
        }
        return x;
    };
    const auto finite=[](const Stereo& x){return std::all_of(x.begin(),x.end(),[](const auto& c){return std::all_of(c.begin(),c.end(),[](float v){return std::isfinite(v);});});};
    const auto peak=[](const Stereo& x){double p=0;for(const auto& c:x)for(float v:c)p=std::max(p,std::abs(double(v)));return p;};
    const auto bits=[](const Stereo& a,const Stereo& b){if(a[0].size()!=b[0].size())return false;for(int c=0;c<2;++c)for(size_t n=0;n<a[c].size();++n)if(std::bit_cast<uint32_t>(a[c][n])!=std::bit_cast<uint32_t>(b[c][n]))return false;return true;};
    const auto difference=[](const Stereo& a,const Stereo& b){double sum=0;for(int c=0;c<2;++c)for(size_t n=0;n<a[c].size();++n){const double d=double(a[c][n])-b[c][n];sum+=d*d;}return std::sqrt(sum/(2*a[0].size()));};
    const auto process=[](K& k,Stereo& x,size_t block=512){bool ok=true;for(size_t n=0;n<x[0].size();n+=block)ok=k.process(x[0].data()+n,x[1].data()+n,std::min(block,x[0].size()-n))&&ok;return ok;};
    std::set<std::string> ids; bool descriptors=true;
    for(size_t i=0;i<K::controlCount;++i){const auto& d=K::descriptors()[i];descriptors &= d.id&&d.zh&&d.en&&d.aliases&&d.operation&&d.bank==int(i/8)&&ids.insert(d.id).second;}
    check("48 stable unique bilingual controls and operation descriptions",descriptors&&ids.size()==48);
    check("eight requested controls remain first",std::string(K::descriptors()[0].id)=="depth"&&std::string(K::descriptors()[7].id)=="ambience");
    for(double rate:{8000.,44100.,48000.,96000.,192000.,384000.}) {
        K k; auto x=signal(8192,rate);x[0][13]=-0.f;x[1][31]=-0.f;x[0][29]=2.f;const auto original=x;
        check("neutral is bit identity including signed zero/headroom at "+std::to_string(int(rate)),k.prepare({},rate)&&process(k,x)&&bits(x,original));
    }
    const auto source=signal(48000,48000); std::vector<Stereo> plus;
    for(size_t i=0;i<K::controlCount;++i) {
        S setting{};setting[i]=1;K pos;auto a=source;bool ok=pos.prepare(setting,48000)&&process(pos,a);
        const double changed=difference(a,source);
        check(std::string(K::descriptors()[i].id)+" positive endpoint changes real stereo PCM",ok&&finite(a)&&changed>1e-7&&peak(a)<4,changed);
        setting[i]=-1;K neg;auto b=source;ok=neg.prepare(setting,48000)&&process(neg,b);
        const double signedDifference=difference(a,b);
        check(std::string(K::descriptors()[i].id)+" negative endpoint is distinct and finite",ok&&finite(b)&&difference(b,source)>1e-7&&signedDifference>1e-7&&peak(b)<4,signedDifference);
        plus.push_back(std::move(a));
    }
    double closest=10;
    for(size_t a=0;a<plus.size();++a)for(size_t b=a+1;b<plus.size();++b)closest=std::min(closest,difference(plus[a],plus[b]));
    check("all48 controls have distinct positive-endpoint programme transformations",closest>1e-8,closest);
    for(double rate:{8000.,48000.,384000.})for(int mode=0;mode<4;++mode) {
        S settings{};for(size_t i=0;i<settings.size();++i)settings[i]=mode==0?1.f:mode==1?-1.f:mode==2?(i%2?1.f:-1.f):float(int(i*17%19)-9)/9;
        K k;auto x=signal(size_t(rate),rate);const bool ok=k.prepare(settings,rate)&&process(k,x);
        check("combined extremes remain finite bounded at "+std::to_string(int(rate))+" pattern"+std::to_string(mode),ok&&finite(x)&&peak(x)<8,peak(x));
    }
    {
        S target{};for(size_t i=0;i<48;++i)target[i]=float(int(i%7)-3)*.19f;
        K a,b;auto x=source,y=source;a.prepare({},48000);b.prepare({},48000);a.setSettings(target);b.setSettings(target);
        const bool ok=process(a,x,512)&&process(b,y,113);const double error=difference(x,y);
        check("live smoothing spatial histories and envelopes independent of block partition",ok&&error<1e-9,error);
        target.fill(0);a.setSettings(target);Stereo silence{std::vector<float>(48000),std::vector<float>(48000)};process(a,silence);
        auto neutral=signal(2048,48000);const auto copy=neutral;
        check("all-neutral after settled live return restores bit identity",process(a,neutral)&&bits(neutral,copy));
    }
    {
        const auto sideEnergy=[](const Stereo& x){double s=0;for(size_t n=2048;n<x[0].size();++n){const double d=(double(x[0][n])-x[1][n])*.5;s+=d*d;}return s;};
        S s{};s[1]=1;K wide;auto a=source;wide.prepare(s,48000);process(wide,a);s[1]=-1;K narrow;auto b=source;narrow.prepare(s,48000);process(narrow,b);
        check("width has ordered measurable side-energy direction",sideEnergy(a)>sideEnergy(source)&&sideEnergy(source)>sideEnergy(b));
        S ambience{};ambience[7]=1;K room;Stereo impulse{std::vector<float>(48000),std::vector<float>(48000)};impulse[0][0]=impulse[1][0]=.25f;
        bool ok=room.prepare(ambience,48000)&&process(room,impulse);double tail=0;for(int c=0;c<2;++c)for(size_t n=4800;n<48000;++n)tail+=double(impulse[c][n])*impulse[c][n];
        check("ambience produces a real decaying post100ms impulse tail",ok&&tail>1e-12&&tail<1,tail);
        auto quiet=Stereo{std::vector<float>(48000),std::vector<float>(48000)};K silent;S all{};all.fill(1);
        check("all active controls add no signal to digital zero",silent.prepare(all,48000)&&process(silent,quiet)&&peak(quiet)==0);
    }
    {
        const auto lateColour = [&](double rate, bool adjustLive = false) {
            S settings{};
            settings[7] = 1.f; // Ambience, with no early-reflection controls.
            Stereo impulse{std::vector<float>(size_t(rate * .038)), std::vector<float>(size_t(rate * .038))};
            impulse[0][0] = impulse[1][0] = .25f;
            K kernel;
            if (!kernel.prepare(adjustLive ? S{} : settings, rate))
                return std::numeric_limits<double>::quiet_NaN();
            if (adjustLive) {
                Stereo silence{std::vector<float>(size_t(rate * .021)), std::vector<float>(size_t(rate * .021))};
                if (!kernel.setSettings(settings) || !process(kernel, silence))
                    return std::numeric_limits<double>::quiet_NaN();
            }
            if (!process(kernel, impulse))
                return std::numeric_limits<double>::quiet_NaN();
            // Isolate the first late delay line, before the next line arrives.
            const auto start = size_t(std::round(rate * .0297));
            const auto stop = size_t(std::round(rate * .0371));
            const auto magnitude = [&](double hz) {
                double real = 0., imaginary = 0.;
                for (auto frame = start; frame < stop; ++frame) {
                    const auto angle = 2. * std::numbers::pi * hz * double(frame - start) / rate;
                    real += impulse[0][frame] * std::cos(angle);
                    imaginary += impulse[0][frame] * std::sin(angle);
                }
                return std::hypot(real, imaginary);
            };
            return 20. * std::log10(magnitude(8000.) / magnitude(500.));
        };
        const auto reference = lateColour(48000.);
        // The original first-order pole for the ambience-only setting is 0.35.
        check("48 kHz ambience retains the original late reflection colour",
              std::abs(reference + 2.6053391327) < 1e-4, reference);
        for (double rate : {44100., 88200., 96000., 176400., 192000., 352800., 384000.}) {
            const auto error = lateColour(rate) - reference;
            check("ambience late reflection colour stays near 48 kHz at " + std::to_string(int(rate)),
                  std::abs(error) < .45, error);
        }
        const auto liveDifference = lateColour(96000., true) - lateColour(96000.);
        check("live ambience adjustment uses the prepared sample rate after its ramp",
              std::abs(liveDifference) < 1e-8, liveDifference);
    }
    {
        S s{};for(size_t i=0;i<48;++i)s[i]=float(int(i%11)-5)*.13749f;
        std::array<uint8_t,K::stateSize> bytes{},again{};S decoded{};
        check("IVP1 exact canonical roundtrip",K::encodeState(s,bytes)&&K::decodeState(bytes.data(),bytes.size(),decoded)&&decoded==K::canonical(s)&&K::encodeState(decoded,again)&&again==bytes&&bytes[0]=='I'&&bytes[1]=='V'&&bytes[2]=='P'&&bytes[3]=='1');
        const auto saved=decoded;auto bad=bytes;bad[0]='X';check("bad magic length null never partially restore",!K::decodeState(bad.data(),bad.size(),decoded)&&!K::decodeState(bytes.data(),195,decoded)&&!K::decodeState(bytes.data(),197,decoded)&&!K::decodeState(nullptr,196,decoded)&&decoded==saved);
        for(float invalid:{std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity(),1.0001f,-1.0001f}){
            bad=bytes;const auto word=std::bit_cast<uint32_t>(invalid);for(int b=0;b<4;++b)bad[4+47*4+b]=uint8_t(word>>(8*b));
            check("invalid last raw target rejected before snapping",!K::decodeState(bad.data(),bad.size(),decoded)&&decoded==saved);
        }
        const auto original=bytes;s[47]=2;check("invalid encode preserves full prior bytes",!K::encodeState(s,bytes)&&bytes==original);
        K k;check("invalid rate refuses preparation",!k.prepare({},0)&&!k.prepare({},7999)&&!k.prepare({},384001)&&!k.prepare({},std::numeric_limits<double>::infinity()));
    }
    {
        K k;k.prepare({},48000);Stereo bad{std::vector<float>(256,.1f),std::vector<float>(256,.1f)};bad[1].back()=std::numeric_limits<float>::quiet_NaN();
        check("nonfinite tail fails full block closed",!process(k,bad)&&peak(bad)==0);
        k.reset();auto healthy=signal(256,48000);check("reset cannot heal a processing failure",!process(k,healthy)&&peak(healthy)==0);
        k.release();healthy=signal(256,48000);check("successful prepare rearms processing",k.prepare({},48000)&&process(k,healthy)&&peak(healthy)>0);
    }
    const auto failed=std::count_if(cases.begin(),cases.end(),[](const Case& c){return !c.passed;});
    std::ostringstream report;report<<std::setprecision(17)<<"{\"audioStreamsStarted\":false,\"count\":"<<cases.size()<<",\"failed\":"<<failed<<",\"cases\":[";
    for(size_t n=0;n<cases.size();++n){const auto& c=cases[n];if(n)report<<',';report<<"{\"name\":"<<std::quoted(c.name)<<",\"passed\":"<<(c.passed?"true":"false")<<",\"metric\":";if(std::isfinite(c.metric))report<<c.metric;else report<<"null";report<<'}';}
    report<<"]}";std::cout<<report.str()<<'\n';
    if(argc>2)return 3;if(argc==2){if(std::filesystem::exists(argv[1]))return 2;std::ofstream file(argv[1],std::ios::binary);file<<report.str();file.flush();if(!file)return 2;}
    return failed?1:0;
}
