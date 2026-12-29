#include "audio/CompressorKernel.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>
#if defined(AURA_COMPRESSOR_LEGACY_ORACLE)
// The isolated v967 target supplies the exact pre-change kernel from Git,
// renamed into a separate namespace. Ordinary project builds need no fixture.
#include "legacy/CompressorKernel.h"
#endif

// Original scalar expectations use the closed-form transfer/step responses,
// not the implementation's recurrence or a second copy of its gain computer.
int main(int argc, char** argv)
{
    using Kernel = aura::CompressorKernel; using Settings = aura::CompressorSettings;
    struct Case { std::string name; bool passed; double metric, limit; };
    std::vector<Case> cases;
    const auto check = [&](const std::string& name, bool passed, double metric = 0, double limit = 0)
    { cases.push_back({name, passed, metric, limit}); };
    Settings curve; curve.thresholdDb = -24; curve.ratio = 4; curve.kneeDb = 12;
    for (const auto [input, expected] : {std::pair{-40., 0.}, {-30., 0.}, {-24., 1.125}, {-18., 4.5}, {0., 18.}})
    {
        const double error = std::abs(Kernel::gainReductionDb(input, curve) - expected);
        check("independent soft knee at " + std::to_string(input), error < 1e-12, error, 1e-12);
    }
    curve.kneeDb = 0;
    check("hard knee has exact 4:1 line above threshold", Kernel::gainReductionDb(-12, curve) == 9 && Kernel::gainReductionDb(-24, curve) == 0);
    curve.ratio = 1;
    check("ratio one has zero static reduction", Kernel::gainReductionDb(12, curve) == 0);
    check("digital silence is not nonfinite failure", Kernel::gainReductionDb(-std::numeric_limits<double>::infinity(), curve) == 0);
    check("invalid static requests are not silently healed", std::isnan(Kernel::gainReductionDb(std::numeric_limits<double>::infinity(), curve)));
    const auto bitsEqual = [](const std::vector<float>& a, const std::vector<float>& b)
    {
        if (a.size() != b.size()) return false;
        for (size_t n = 0; n < a.size(); ++n) if (std::bit_cast<uint32_t>(a[n]) != std::bit_cast<uint32_t>(b[n])) return false;
        return true;
    };
    for (const double rate : {8000., 44100., 48000., 192000., 384000.})
    {
        const auto tag = std::to_string(int(rate)) + " Hz ";
        Settings settings; settings.thresholdDb = -30; settings.ratio = 4; settings.kneeDb = 0;
        settings.attackMs = 10; settings.releaseMs = 150;
        Kernel effect; check(tag + "prepares", effect.prepare(settings, rate));
        const size_t attackFrames = size_t(std::lround(rate * .01));
        std::vector<float> left(attackFrames, .5f), right(attackFrames, -.125f);
        const bool processed = effect.process(left.data(), right.data(), attackFrames);
        const double target = .75 * (20 * std::log10(.5) + 30);
        const double expected = target * (1 - std::exp(-double(attackFrames) / (rate * .01)));
        const double attackError = std::abs(effect.lastBlockGainReductionDb() - expected);
        check(tag + "attack follows independent 63.2 percent closed form", processed && attackError < 1e-8, attackError, 1e-8);
        double linkError = 0; for (size_t n = 0; n < left.size(); ++n) linkError = std::max(linkError, std::abs(double(left[n]) + 4 * right[n]));
        check(tag + "strong left peak applies the identical gain to quiet opposite-polarity right", linkError == 0, linkError, 0);
        const size_t releaseFrames = size_t(std::lround(rate * .15));
        left.assign(releaseFrames - 1, 0); right.assign(releaseFrames - 1, 0);
        const bool releaseHead = effect.process(left.data(), right.data(), left.size());
        float zeroLeft = 0, zeroRight = 0;
        const bool releaseTail = effect.process(&zeroLeft, &zeroRight, 1);
        const double releaseError = std::abs(effect.lastBlockGainReductionDb() - expected * std::exp(-double(releaseFrames) / (rate * .15)));
        check(tag + "release follows independent one-time-constant decay", releaseHead && releaseTail && releaseError < 1e-8 && zeroLeft == 0 && zeroRight == 0, releaseError, 1e-8);
    }
    {
        Kernel effect; Settings settings; settings.ratio = 1;
        effect.prepare(settings, 48000);
        std::vector<float> left{-.75f, .5f, -0.f, 0.f, std::bit_cast<float>(uint32_t(1))}, right = left;
        const auto original = left;
        check("unity preserves exact float bits including signed zero and subnormal", effect.process(left.data(), right.data(), left.size()) && bitsEqual(left, original) && bitsEqual(right, original));
        settings = {}; settings.mix = 0; effect.prepare(settings, 48000);
        left.assign(4096, .75f); right.assign(4096, -.25f); const auto originalLeft = left, originalRight = right;
        check("dry audio is bit exact while real detector still advances", effect.process(left.data(), right.data(), left.size())
            && bitsEqual(left, originalLeft) && bitsEqual(right, originalRight) && effect.lastBlockGainReductionDb() > 1);
        settings = {}; effect.prepare(settings, 48000);
        left.assign(1, .5f); right.assign(1, .25f); effect.process(left.data(), right.data(), 1);
        check("finite attack permits transient overshoot instead of inventing a brickwall", left[0] > .4f && left[0] < .5f);
    }
    {
        Settings settings; settings.ratio = 1;
        Kernel effect; effect.prepare(settings, 48000); settings.makeupDb = 6; effect.setSettings(settings);
        std::vector<float> left(480, .25f), right(480, -.125f);
        bool processed = effect.process(left.data(), right.data(), left.size());
        const double target = std::pow(10., .3);
        const double midError = std::abs(double(left.back()) - .25 * (1 + (target - 1) * .5));
        check("manual makeup uses a real 20ms amplitude ramp rather than a step", processed && left.front() > .25f && left.front() < .251f && midError < 2e-8, midError, 2e-8);
        left.assign(480, .25f); right.assign(480, -.125f); processed &= effect.process(left.data(), right.data(), left.size());
        const double endError = std::abs(double(left.back()) - .25 * target);
        check("makeup reaches its requested gain after exactly20ms", processed && endError < 2e-8, endError, 2e-8);
        settings.mix = 0; effect.setSettings(settings); left.assign(960, .25f); right.assign(960, -.125f); effect.process(left.data(), right.data(), left.size());
        check("wet mix reaches exact dry without hidden makeup", left.front() > .25f && left.back() == .25f && right.back() == -.125f);
    }
    {
        const size_t frames = 10007; std::vector<float> inputLeft(frames), inputRight(frames);
        for (size_t n = 0; n < frames; ++n) { inputLeft[n] = float(.7 * std::sin(.17 * double(n))); inputRight[n] = float(.13 * std::cos(.11 * double(n))); }
        auto wholeLeft = inputLeft, wholeRight = inputRight, partsLeft = inputLeft, partsRight = inputRight;
        Kernel whole, parts; Settings settings; whole.prepare(settings, 48000); parts.prepare(settings, 48000);
        const bool full = whole.process(wholeLeft.data(), wholeRight.data(), frames); bool chunked = true;
        const size_t sizes[]{1, 17, 511, 3, 256}; size_t offset = 0, index = 0;
        while (offset < frames) { const size_t count = std::min(sizes[index++ % 5], frames - offset); chunked &= parts.process(partsLeft.data()+offset, partsRight.data()+offset, count); offset += count; }
        check("irregular block partitions produce identical complete PCM", full && chunked && bitsEqual(wholeLeft, partsLeft) && bitsEqual(wholeRight, partsRight));
        bool bounded = true; for (size_t n = 0; n < frames; ++n) bounded &= std::abs(wholeLeft[n]) <= std::abs(inputLeft[n]) && std::abs(wholeRight[n]) <= std::abs(inputRight[n]);
        check("zero makeup does not amplify either channel", bounded);
        auto alias = inputLeft, referenceLeft = inputLeft, referenceRight = inputLeft;
        Kernel same, independent; same.prepare(settings, 48000); independent.prepare(settings, 48000);
        check("explicit identical-plane support does not apply gain twice", same.process(alias.data(), alias.data(), frames)
            && independent.process(referenceLeft.data(), referenceRight.data(), frames) && bitsEqual(alias, referenceLeft));
    }
    {
        Settings settings; Kernel effect, reference; effect.prepare(settings, 48000); reference.prepare(settings, 48000);
        std::vector<float> left(32, .5f), right(32, -.2f), otherLeft = left, otherRight = right;
        effect.process(left.data(), right.data(), left.size()); reference.process(otherLeft.data(), otherRight.data(), otherLeft.size());
        left.assign(32, .5f); right.assign(32, -.2f); right.back() = std::numeric_limits<float>::quiet_NaN();
        const bool failed = !effect.process(left.data(), right.data(), left.size());
        check("nonfinite tail rejects and zeroes the whole block", failed && std::all_of(left.begin(), left.end(), [](float x){return x==0;}) && std::all_of(right.begin(), right.end(), [](float x){return x==0;}));
        left.assign(32,.5f); right.assign(32,-.2f); otherLeft=left; otherRight=right;
        effect.process(left.data(), right.data(), left.size()); reference.process(otherLeft.data(), otherRight.data(), otherLeft.size());
        check("rejected input cannot advance detector history", bitsEqual(left, otherLeft) && bitsEqual(right, otherRight));
        settings.ratio=1; effect.prepare(settings,48000); reference.prepare(settings,48000); settings.makeupDb=12;
        effect.setSettings(settings); reference.setSettings(settings);
        float hugeLeft=std::numeric_limits<float>::max(), hugeRight=-hugeLeft;
        check("unrepresentable finite output fails zero instead of clipping", !effect.process(&hugeLeft,&hugeRight,1) && hugeLeft==0 && hugeRight==0);
        left.assign(32,.25f); right.assign(32,-.125f); otherLeft=left; otherRight=right;
        effect.process(left.data(),right.data(),left.size()); reference.process(otherLeft.data(),otherRight.data(),otherLeft.size());
        check("output overflow cannot consume ramps or envelope history", bitsEqual(left,otherLeft)&&bitsEqual(right,otherRight));
        settings.makeupDb=0; effect.prepare(settings,48000); float aboveLeft=2, aboveRight=-1.5f;
        check("valid float headroom is not silently clipped", effect.process(&aboveLeft,&aboveRight,1)&&aboveLeft==2&&aboveRight==-1.5f);
    }
    {
        Settings settings{-27.23f,3.37f,.35f,275.3f,8.42f,2.12f,.357f}, decoded;
        std::array<uint8_t,Kernel::stateSize> bytes{}, again{};
        const bool encoded=Kernel::encodeState(settings,bytes), restored=Kernel::decodeState(bytes.data(),bytes.size(),decoded);
        check("CMP1 targets round trip canonically and byte-identically", encoded&&restored&&decoded==Kernel::canonical(settings)&&Kernel::encodeState(decoded,again)&&bytes==again&&bytes[0]=='C'&&bytes[1]=='M'&&bytes[2]=='P'&&bytes[3]=='1');
        const auto saved=decoded; auto bad=bytes; bad[0]='X';
        check("bad state magic never partially changes target", !Kernel::decodeState(bad.data(),bad.size(),decoded)&&decoded==saved);
        check("truncated and oversized state are rejected without writes", !Kernel::decodeState(bytes.data(),bytes.size()-1,decoded)&&!Kernel::decodeState(bytes.data(),bytes.size()+1,decoded)&&decoded==saved);
        bad=bytes; const auto nan=std::bit_cast<uint32_t>(std::numeric_limits<float>::quiet_NaN()); for(unsigned b=0;b<4;++b)bad[4+b]=uint8_t(nan>>(8*b));
        check("nonfinite encoded parameter rejects entire state",!Kernel::decodeState(bad.data(),bad.size(),decoded)&&decoded==saved);
        const auto original=bytes; settings.ratio=0;
        check("failed encode retains previous complete bytes",!Kernel::encodeState(settings,bytes)&&bytes==original);
        Kernel effect; check("invalid lifecycle rates are refused",!effect.prepare({},0)&&!effect.prepare({},384001)&&!effect.prepare({},std::numeric_limits<double>::infinity()));
    }
    // Independently evaluate the analog one-pole HPF with the bilinear mapping
    // s=j*tan(pi*f/Fs). Add its closed-form startup term; do not reproduce the
    // implementation's filter recurrence. The original hard-knee law and its
    // analytic envelope poles then predict the observed maximum GR.
    for (const double rate : {8000., 44100., 48000., 192000., 384000.})
    {
        for (const float cutoff : {1.f, 80.f, 300.f})
            for (const double frequency : {20., double(cutoff), 2500.})
            {
                Settings s; s.thresholdDb=-36; s.ratio=4; s.kneeDb=0; s.attackMs=.1f; s.releaseMs=10; s.detectorHighpassHz=cutoff;
                const auto frames=std::max(size_t(4096),size_t(rate*.08));
                std::vector<float> l(frames),r(frames,0);
                const double omega=2*std::numbers::pi*frequency/rate;
                const double wc=std::tan(std::numbers::pi*cutoff/rate);
                const std::complex<double> jw(0,std::tan(std::numbers::pi*frequency/rate));
                const auto response=jw/(wc+jw);
                const double pole=(1-wc)/(1+wc), attack=std::exp(-1/(double(s.attackMs)*.001*rate)), release=std::exp(-1/(.01*rate));
                double envelope=0,maximum=0;
                for(size_t n=0;n<frames;++n)
                {
                    l[n]=float(.5*std::sin(omega*double(n)));
                    const double filtered=.5*(std::abs(response)*std::sin(omega*double(n)+std::arg(response))
                        -response.imag()*std::pow(pole,double(n)));
                    const double magnitude=std::abs(filtered);
                    const double target=magnitude>0?.75*std::max(0.,20*std::log10(magnitude)+36):0;
                    envelope+=(target-envelope)*(1-(target>envelope?attack:release));
                    maximum=std::max(maximum,envelope);
                }
                Kernel k; const bool ok=k.prepare(s,rate)&&k.process(l.data(),r.data(),frames);
                const double error=std::abs(k.lastBlockGainReductionDb()-maximum);
                check("detector analytic bilinear response/startup "+std::to_string(int(rate))+"/"+std::to_string(int(cutoff))+"/"+std::to_string(int(frequency)),ok&&error<5e-5,error,5e-5);
            }
        Settings s; s.ratio=1; s.detectorHighpassHz=300;
        Kernel k; k.prepare(s,rate);
        std::vector<float> l{-.75f,.5f,-0.f,0.f,std::bit_cast<float>(uint32_t(1)),2.f,-3.f,std::numeric_limits<float>::max()},r=l;
        const auto original=l;
        check("active detector cannot high-pass programme at ratio1 "+std::to_string(int(rate)),k.process(l.data(),r.data(),l.size())&&bitsEqual(l,original)&&bitsEqual(r,original));
    }
    {
        const auto reductionFor=[&](double frequency,float cutoff)
        {
            Settings s; s.thresholdDb=-18; s.ratio=4; s.kneeDb=0; s.detectorHighpassHz=cutoff;
            Kernel k; k.prepare(s,48000); std::vector<float> l(480),r(480);
            bool success=true;
            for(size_t block=0;block<300;++block)
            {
                for(size_t n=0;n<l.size();++n){l[n]=float(.5*std::sin(2*std::numbers::pi*frequency*double(block*l.size()+n)/48000));r[n]=-l[n]*.25f;}
                success&=k.process(l.data(),r.data(),l.size());
                for(size_t n=0;n<l.size();++n)success&=l[n]==-4*r[n];
            }
            return success?k.lastBlockGainReductionDb():-1000.;
        };
        const double bassOff=reductionFor(30,0),bassOn=reductionFor(30,300);
        check("30Hz programme drives materially less linked reduction through detector HPF",bassOff>7&&bassOn>=0&&bassOn<.001,bassOff-bassOn,7);
        const double upperOff=reductionFor(3000,0),upperOn=reductionFor(3000,300);
        check("upper-band peaks still compress with near-original sensitivity",upperOff>5&&upperOn>5&&std::abs(upperOff-upperOn)<.1,std::abs(upperOff-upperOn),.1);
    }
    {
        // A constant input gives a particularly discriminating history check:
        // resetting the detector at a target change would create a new pulse.
        Settings s; s.detectorHighpassHz=300; s.mix=0; s.thresholdDb=-36;
        Kernel changed,reference; changed.prepare(s,48000); reference.prepare(s,48000);
        std::vector<float> l(48000,.5f),r(48000,-.125f),a=l,b=r;
        changed.process(l.data(),r.data(),l.size());reference.process(a.data(),b.data(),a.size());
        s.makeupDb=6; changed.setSettings(s);
        l.assign(128,.5f);r.assign(128,-.125f);a=l;b=r;
        changed.process(l.data(),r.data(),l.size());reference.process(a.data(),b.data(),a.size());
        check("live unrelated target change retains hot HPF and reduction histories",bitsEqual(l,a)&&bitsEqual(r,b)&&changed.lastBlockGainReductionDb()==reference.lastBlockGainReductionDb());
        changed.reset();Kernel fresh;fresh.prepare(s,48000);l.assign(128,.5f);r.assign(128,-.125f);a=l;b=r;
        changed.process(l.data(),r.data(),l.size());fresh.process(a.data(),b.data(),a.size());
        check("explicit reset matches fresh requested HPF/filter/envelope/ramp state",bitsEqual(l,a)&&bitsEqual(r,b)&&changed.lastBlockGainReductionDb()==fresh.lastBlockGainReductionDb());
    }
    {
        // An ON/OFF/coefficient edit at the same sample boundary must be
        // independent of host block partition, including during both ramps.
        Kernel whole,parts;Settings s;whole.prepare(s,48000);parts.prepare(s,48000);
        bool ok=true,exact=true;size_t position=0;
        for(const float cutoff:{0.f,300.f,1.f,80.f,0.f,250.f,0.f})
        {
            s.detectorHighpassHz=cutoff;ok&=whole.setSettings(s)&&parts.setSettings(s);
            const size_t frames=cutoff==80?131:1379;
            std::vector<float> l(frames),r(frames);
            for(size_t n=0;n<frames;++n){l[n]=float(.7*std::sin(.017*double(position+n)));r[n]=float(.13*std::cos(.031*double(position+n)));}
            auto a=l,b=r;ok&=whole.process(l.data(),r.data(),frames);
            size_t offset=0;
            for(size_t index=0;offset<frames;++index){const size_t sizes[]{1,17,113,3,256};const auto count=std::min(sizes[index%5],frames-offset);ok&=parts.process(a.data()+offset,b.data()+offset,count);offset+=count;}
            exact&=bitsEqual(l,a)&&bitsEqual(r,b);position+=frames;
        }
        check("live HPF ON OFF and cutoff ramps are sample-partition invariant",ok&&exact);
        s.detectorHighpassHz=300;Kernel alias,independent;alias.prepare(s,48000);independent.prepare(s,48000);
        std::vector<float> l(4096);for(size_t n=0;n<l.size();++n)l[n]=float(.8*std::sin(.11*double(n)));auto a=l,b=l;
        check("active HPF identical-plane alias retains linked single gain",alias.process(l.data(),l.data(),l.size())&&independent.process(a.data(),b.data(),a.size())&&bitsEqual(l,a));
    }
    {
        Settings s;s.thresholdDb=-36;s.ratio=4;s.kneeDb=0;s.attackMs=.1f;s.releaseMs=10;
        Kernel k;k.prepare(s,48000);
        std::vector<float> l(48000,.5f),r(48000,-.125f);bool ok=k.process(l.data(),r.data(),l.size());
        float a=.5f,b=-.125f;ok&=k.process(&a,&b,1);const double before=k.lastBlockGainReductionDb();
        s.detectorHighpassHz=300;ok&=k.setSettings(s);a=.5f;b=-.125f;ok&=k.process(&a,&b,1);
        const double firstChange=std::abs(k.lastBlockGainReductionDb()-before);
        check("enabling hot detector HPF begins smoothly rather than switching its level",ok&&before>20&&firstChange<.001,firstChange,.001);

        k.prepare(s,48000);l.assign(48000,.5f);r.assign(48000,-.125f);ok=k.process(l.data(),r.data(),l.size());
        s.detectorHighpassHz=0;ok&=k.setSettings(s);a=.5f;b=-.125f;ok&=k.process(&a,&b,1);
        const double firstOff=k.lastBlockGainReductionDb();
        check("disabling HPF does not instantly restore a full-band DC trigger",ok&&firstOff<1e-8,firstOff,1e-8);
        l.assign(959,.5f);r.assign(959,-.125f);ok&=k.process(l.data(),r.data(),l.size());
        const double previous=k.lastBlockGainReductionDb(),target=.75*(20*std::log10(.5)+36);
        a=.5f;b=-.125f;ok&=k.process(&a,&b,1);
        const double expected=previous+(target-previous)*(1-std::exp(-1/(double(s.attackMs)*.001*48000)));
        const double endError=std::abs(k.lastBlockGainReductionDb()-expected);
        check("after20ms OFF uses the exact original full-band detector target",ok&&previous>20&&endError<1e-10,endError,1e-10);
    }
    {
        // Invalid-tail and overflow failures occur after an edit is queued;
        // the reference deliberately never receives the rejected block.
        Settings s;s.detectorHighpassHz=80;s.ratio=1;
        Kernel failed,reference;failed.prepare(s,48000);reference.prepare(s,48000);
        s.detectorHighpassHz=300;s.makeupDb=12;failed.setSettings(s);reference.setSettings(s);
        std::vector<float> l(64,.25f),r(64,-.125f),a=l,b=r;r.back()=std::numeric_limits<float>::infinity();
        bool ok=!failed.process(l.data(),r.data(),l.size());
        l.assign(64,.25f);r.assign(64,-.125f);l.back()=std::numeric_limits<float>::max();r.back()=-l.back();
        ok&=!failed.process(l.data(),r.data(),l.size());
        ok&=std::all_of(l.begin(),l.end(),[](float x){return x==0;})&&std::all_of(r.begin(),r.end(),[](float x){return x==0;});
        // Now activate real compression: equality observes filter, coefficient,
        // enable, envelope and output-gain ramp rollback together.
        s.ratio=4;failed.setSettings(s);reference.setSettings(s);
        l.assign(2048,.25f);r.assign(2048,-.125f);a=l;b=r;
        ok&=failed.process(l.data(),r.data(),l.size())&&reference.process(a.data(),b.data(),a.size());
        check("failed HPF calls roll back all filter coefficient and envelope ramps",ok&&bitsEqual(l,a)&&bitsEqual(r,b)&&failed.lastBlockGainReductionDb()==reference.lastBlockGainReductionDb());
    }
    {
        Settings s{-27.23f,3.37f,.35f,275.3f,8.42f,2.12f,.357f,123.49f},decoded;
        std::array<uint8_t,Kernel::extendedStateSize> bytes{},again{};
        check("CMP2 eight targets round trip at integer detector Hz",Kernel::encodeState(s,bytes)&&Kernel::decodeState(bytes.data(),bytes.size(),decoded)&&decoded==Kernel::canonical(s)&&decoded.detectorHighpassHz==123&&Kernel::encodeState(decoded,again)&&bytes==again&&bytes[3]=='2');
        const auto saved=decoded;
        auto bad=bytes;bad[3]='1';
        check("CMP1 magic with CMP2 length is not accepted",!Kernel::decodeState(bad.data(),bad.size(),decoded)&&decoded==saved);
        check("CMP2 magic cannot be truncated to CMP1 length",!Kernel::decodeState(bytes.data(),Kernel::stateSize,decoded)&&decoded==saved);
        for(const float value:{-.01f,300.01f,std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity()})
        {
            bad=bytes;const auto bits=std::bit_cast<uint32_t>(value);for(unsigned n=0;n<4;++n)bad[32+n]=uint8_t(bits>>(8*n));
            check("invalid raw CMP2 detector Hz rejects before snapping "+std::to_string(value),!Kernel::decodeState(bad.data(),bad.size(),decoded)&&decoded==saved);
        }
        std::array<uint8_t,Kernel::stateSize> old{};old.fill(0x5a);const auto untouched=old;
        check("legacy encoder refuses enabled HPF without erasing output",!Kernel::encodeState(s,old)&&old==untouched);
        s.detectorHighpassHz=.1f;
        check("legacy encoder refuses nonzero raw Hz even when canonical OFF",!Kernel::encodeState(s,old)&&old==untouched);
        s.detectorHighpassHz=0;
        check("CMP1 always restores explicit detector OFF",Kernel::encodeState(s,old)&&Kernel::decodeState(old.data(),old.size(),decoded)&&decoded.detectorHighpassHz==0);
        s.detectorHighpassHz=-.1f;const auto before=bytes;
        check("invalid HPF encode does not partially replace CMP2",!Kernel::encodeState(s,bytes)&&bytes==before);
        Kernel k;s.detectorHighpassHz=80;k.prepare(s,48000);s.detectorHighpassHz=301;
        check("invalid live HPF target rejects without releasing the kernel",!k.setSettings(s)&&k.isPrepared());
        k.release();float l=.1f,r=-.2f;
        check("release unprepares filter and retains fail-zero process contract",!k.isPrepared()&&k.sampleRate()==0&&!k.process(&l,&r,1)&&l==0&&r==0);
    }
#if defined(AURA_COMPRESSOR_LEGACY_ORACLE)
    for(const double rate:{8000.,44100.,48000.,192000.,384000.})
    {
        Kernel current;aura_v966::CompressorKernel legacy;Settings s{-27.23f,3.37f,.35f,275.3f,8.42f,2.12f,.357f};
        aura_v966::CompressorSettings old{s.thresholdDb,s.ratio,s.attackMs,s.releaseMs,s.kneeDb,s.makeupDb,s.mix};
        bool exact=current.prepare(s,rate)&&legacy.prepare(old,rate);size_t position=0;
        for(size_t block=0;block<37;++block)
        {
            if(block==11){s.makeupDb=6;s.mix=.713f;old.makeupDb=s.makeupDb;old.mix=s.mix;exact&=current.setSettings(s)&&legacy.setSettings(old);}
            if(block==23){s.thresholdDb=-18;s.ratio=2;s.kneeDb=0;old.thresholdDb=s.thresholdDb;old.ratio=s.ratio;old.kneeDb=s.kneeDb;exact&=current.setSettings(s)&&legacy.setSettings(old);}
            const auto frames=size_t(1+(block*113)%1024);std::vector<float> l(frames),r(frames);
            for(size_t n=0;n<frames;++n){l[n]=float(.7*std::sin(.017*double(position+n)));r[n]=float(.13*std::cos(.031*double(position+n)));}
            auto a=l,b=r;exact&=current.process(l.data(),r.data(),frames)&&legacy.process(a.data(),b.data(),frames)&&bitsEqual(l,a)&&bitsEqual(r,b)&&current.lastBlockGainReductionDb()==legacy.lastBlockGainReductionDb();position+=frames;
        }
        std::array<uint8_t,Kernel::stateSize> a{},b{};exact&=Kernel::encodeState(s,a)&&aura_v966::CompressorKernel::encodeState(old,b)&&a==b;
        check("default OFF PCM envelopes live ramps and CMP1 bytes equal exact v966 source "+std::to_string(int(rate)),exact);
    }
#endif
    const auto failed=std::count_if(cases.begin(),cases.end(),[](const Case& c){return !c.passed;});
    std::ostringstream report; report<<std::setprecision(17)<<"{\"audioStreamsStarted\":false,\"count\":"<<cases.size()<<",\"failed\":"<<failed<<",\"cases\":[";
    for(size_t n=0;n<cases.size();++n){const auto& c=cases[n];if(n)report<<',';report<<"{\"name\":"<<std::quoted(c.name)<<",\"passed\":"<<(c.passed?"true":"false")<<",\"metric\":";if(std::isfinite(c.metric))report<<c.metric;else report<<"null";report<<",\"limit\":"<<c.limit<<'}';}
    report<<"]}"; std::cout<<report.str()<<'\n';
    if(argc>2)return 3;
    if(argc==2){if(std::filesystem::exists(argv[1]))return 2;std::ofstream file(argv[1],std::ios::binary);file<<report.str();file.flush();if(!file)return 2;}
    return failed?1:0;
}
