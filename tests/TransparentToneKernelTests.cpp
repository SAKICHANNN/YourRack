#include "audio/TransparentToneKernel.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>

namespace
{
using K = aura::TransparentToneKernel;
using S = K::Settings;
using Stereo = std::array<std::vector<float>,2>;
constexpr double tau = 2*std::numbers::pi_v<double>;
Stereo signal(std::size_t count, double rate)
{
    Stereo x{std::vector<float>(count),std::vector<float>(count)};
    std::uint32_t random = 0x962431u;
    for (std::size_t n = 0; n < count; ++n)
    {
        random = random*1664525u+1013904223u;
        const double t = double(n)/rate, noise = (double(random)/4294967296.-.5)*.03;
        const double common = .16*std::sin(tau*61*t)+.08*std::sin(tau*1277*t);
        const double side = .07*std::sin(tau*307*t)+.04*std::sin(tau*std::min(7103.,rate*.38)*t);
        x[0][n] = float(common+side+noise); x[1][n] = float(common-side-.7*noise);
    }
    return x;
}
bool process(K &kernel, Stereo &x, std::size_t chunk = 512)
{
    bool ok = true;
    for (std::size_t n = 0; n < x[0].size(); n += chunk)
        ok = kernel.process(x[0].data()+n,x[1].data()+n,std::min(chunk,x[0].size()-n)) && ok;
    return ok;
}
double peak(const Stereo &x)
{
    double result = 0;
    for (const auto &channel : x) for (float v : channel)
    {
        if (!std::isfinite(v)) return std::numeric_limits<double>::infinity();
        result = std::max(result,std::abs(double(v)));
    }
    return result;
}
double maxDifference(const Stereo &a, const Stereo &b, double factor = 1)
{
    double result = 0;
    for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 0; n < a[c].size(); ++n)
        result = std::max(result,std::abs(double(a[c][n])-factor*b[c][n]));
    return result;
}
bool sameBits(const Stereo &a, const Stereo &b)
{
    for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 0; n < a[c].size(); ++n)
        if (std::bit_cast<std::uint32_t>(a[c][n]) != std::bit_cast<std::uint32_t>(b[c][n])) return false;
    return true;
}
std::complex<double> rawResponse(const S &setting, double rate, double hz)
{
    const auto z = std::polar(1.,-tau*hz/rate), z2 = z*z;
    std::complex<double> result{1,0};
    const auto targets = K::canonical(setting);
    for (std::size_t n = 0; n < targets.size(); ++n)
    {
        const auto &d = K::descriptors()[n];
        const auto c = aura::ParametricEqKernel::coefficients({d.type,d.frequencyHz,3*targets[n],d.q},rate);
        result *= (c.b0+c.b1*z+c.b2*z2)/(1.+c.a1*z+c.a2*z2);
    }
    return result;
}
}

int main(int argc, char **argv)
{
    if (argc > 2) return 3;
    if (argc == 2 && std::filesystem::exists(argv[1])) return 2;
    struct Case { std::string name; bool passed; double metric; };
    std::vector<Case> cases;
    const auto check = [&](std::string name, bool ok, double metric = 0) { cases.push_back({std::move(name),ok,metric}); };
    const std::array<const char *,6> ids{"warmth","body","brightness","air","extension","weight"};
    bool descriptors = true;
    for (std::size_t n = 0; n < ids.size(); ++n)
    {
        const auto &d = K::descriptors()[n];
        descriptors = descriptors && d.id && ids[n] == std::string(d.id) && d.zh && d.en && d.aliases && d.operation;
    }
    check("six stable bilingual controls in declared order",descriptors);
    for (double rate : {8000.,44100.,48000.,96000.,192000.,384000.})
    {
        K kernel;
        auto x = signal(8192,rate); x[0][11] = -0.f; x[1][19] = -0.f;
        x[0][123] = std::numeric_limits<float>::max(); x[1][133] = -std::numeric_limits<float>::max();
        const auto copy = x;
        check("neutral exact including signed zero and float extremes at "+std::to_string(int(rate)),
            kernel.prepare({},rate) && process(kernel,x) && sameBits(x,copy) && K::headroomDb({},rate) == 0 && K::response({},rate,rate*.5) == std::complex<double>(1,0));
    }
    S representative{.7f,-.4f,.35f,.6f,1,-.8f};
    double worstResponseError = 0, minimumPad = 0, maximumAdversaryPeak = 0;
    for (double rate : {8000.,44100.,48000.,96000.,192000.,384000.})
    {
        // All endpoint combinations exercise the near-Nyquist and low-frequency
        // pole cases; compare complex response with the specified RBJ cascade.
        for (unsigned mask = 0; mask < 64; ++mask)
        {
            S s{};
            for (std::size_t n = 0; n < s.size(); ++n) s[n] = mask & (1u<<n) ? 1.f : -1.f;
            const double db = K::headroomDb(s,rate);
            minimumPad = std::min(minimumPad,db);
            bool ok = std::isfinite(db) && db < 0;
            double error = 0, largestMagnitude = 0;
            for (int bin = 0; bin <= 128; ++bin)
            {
                const double hz = rate*.5*double(bin)/128;
                const auto response = K::response(s,rate,hz);
                const auto expected = std::pow(10.,db/20)*rawResponse(s,rate,hz);
                error = std::max(error,std::abs(response-expected));
                largestMagnitude = std::max(largestMagnitude,std::abs(response));
                ok = ok && std::isfinite(std::abs(response));
            }
            worstResponseError = std::max(worstResponseError,error);
            K kernel; auto x = signal(1024,rate); const double inputPeak = peak(x);
            ok = kernel.prepare(s,rate) && process(kernel,x,113) && ok;
            check("endpoint design/complex transfer/bounded PCM rate"+std::to_string(int(rate))+" mask"+std::to_string(mask),
                ok && error < 2e-8 && largestMagnitude <= 1.000001 && peak(x) <= inputPeak, error);
        }
        // Actual measured impulse DFT independently checks realization and
        // complex phase, not just the preview coefficient calculation.
        const std::size_t count = std::size_t(std::ceil(rate*.4));
        Stereo impulse{std::vector<float>(count),std::vector<float>(count)};
        impulse[0][0] = 1;
        K kernel; bool ok = kernel.prepare(representative,rate) && process(kernel,impulse);
        double error = 0;
        for (double hz : {0.,35.,90.,180.,350.,1100.,rate*.2,rate*.45,rate*.5})
        {
            std::complex<double> measured{};
            for (std::size_t n = 0; n < count; ++n) measured += double(impulse[0][n])*std::polar(1.,-tau*hz*double(n)/rate);
            error = std::max(error,std::abs(measured-K::response(representative,rate,hz)));
        }
        const bool independent = std::all_of(impulse[1].begin(),impulse[1].end(),[](float v) { return v == 0; });
        check("measured impulse complex response and channel isolation at "+std::to_string(int(rate)),ok && independent && error < 8e-7,error);
    }
    {
        const auto source = signal(24000,48000);
        for (std::size_t control = 0; control < 6; ++control) for (float sign : {-1.f,1.f})
        {
            S s{}; s[control] = sign; K k; auto x = source;
            const bool ok = k.prepare(s,48000) && process(k,x);
            check(std::string(ids[control])+" signed endpoint actually changes PCM "+std::to_string(int(sign)),ok && maxDifference(x,source) > 1e-4,maxDifference(x,source));
        }
        K original; auto base = source; bool ok = original.prepare(representative,48000) && process(original,base);
        for (double factor : {1./1024, .5, 16.,1048576.})
        {
            auto scaled = source;
            for (auto &channel : scaled) for (auto &v : channel) v = float(double(v)*factor);
            K k; ok = k.prepare(representative,48000) && process(k,scaled) && ok;
            const double error = maxDifference(scaled,base,factor)/factor;
            check("amplitude homogeneity without fitted level factor "+std::to_string(factor),ok && error < 2e-7,error);
        }
        auto a = signal(24000,48000), b = signal(24000,44100), sum = a;
        for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 0; n < a[c].size(); ++n) sum[c][n] = a[c][n]+b[c][n];
        K ka,kb,ks; ok = ka.prepare(representative,48000) && kb.prepare(representative,48000) && ks.prepare(representative,48000);
        ok = process(ka,a) && process(kb,b) && process(ks,sum) && ok;
        for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 0; n < a[c].size(); ++n) a[c][n] += b[c][n];
        check("superposition including unrelated stereo material",ok && maxDifference(sum,a) < 2e-7,maxDifference(sum,a));
    }
    {
        constexpr std::size_t count = 48000;
        Stereo probe{std::vector<float>(count),std::vector<float>(count)}, bass = probe, combined = probe;
        for (std::size_t n = 0; n < count; ++n)
        {
            const float p = float(.02*std::sin(tau*3011*double(n)/48000));
            const float b = n >= 12000 && n < 24000 ? float(.9*std::sin(tau*61*double(n)/48000)) : 0;
            for (std::size_t c = 0; c < 2; ++c) { probe[c][n] = p; bass[c][n] = b; combined[c][n] = p+b; }
        }
        K kp,kb,kc;
        bool ok = kp.prepare(representative,48000) && kb.prepare(representative,48000) && kc.prepare(representative,48000);
        ok = process(kp,probe) && process(kb,bass) && process(kc,combined) && ok;
        double error = 0;
        for (std::size_t n = 0; n < count; ++n) error = std::max(error,std::abs(double(combined[0][n])-bass[0][n]-probe[0][n]));
        check("loud bass burst cannot modulate independent treble probe",ok && error < 2e-7,error);
    }
    for (double rate : {8000.,48000.,384000.})
    {
        // A time-reversed sign sequence of the impulse is an adversarial
        // bounded input, approaching the true sample-peak operator norm. It is
        // not a sine sweep, and no measured signal normalization is performed.
        for (int pattern = 0; pattern < 6; ++pattern)
        {
            S s{};
            for (std::size_t n = 0; n < s.size(); ++n)
                s[n] = pattern == 0 ? 1.f : pattern == 1 ? -1.f : pattern == 2 ? (n%2 ? 1.f : -1.f) : pattern == 3 ? (n%2 ? -1.f : 1.f) : 0;
            if (pattern >= 4) s[pattern == 4 ? 4 : 3] = 1;
            const std::size_t count = std::size_t(std::ceil(rate*.4));
            Stereo h{std::vector<float>(count),std::vector<float>(count)}; h[0][0] = 1;
            K impulse; bool ok = impulse.prepare(s,rate) && process(impulse,h);
            Stereo adversary{std::vector<float>(count),std::vector<float>(count)};
            double impulseL1 = 0;
            for (std::size_t n = 0; n < count; ++n)
            {
                const float value = h[0][count-1-n]; impulseL1 += std::abs(double(value));
                adversary[0][n] = value >= 0 ? 1.f : -1.f;
                adversary[1][n] = -adversary[0][n];
            }
            K adversarial; ok = adversarial.prepare(s,rate) && process(adversarial,adversary,113) && ok;
            const double outputPeak = peak(adversary); maximumAdversaryPeak = std::max(maximumAdversaryPeak,outputPeak);
            check("adversarial impulse-sign sample peak at "+std::to_string(int(rate))+" pattern"+std::to_string(pattern),
                ok && outputPeak <= 1 && impulseL1 <= 1 && std::abs(double(adversary[0].back())-impulseL1) < 2e-6,outputPeak);
        }
        S s{}; s.fill(1);
        auto huge = signal(8192,rate); const double before = peak(huge);
        for (auto &channel : huge) for (auto &v : channel) v = float(double(v)*1e30);
        K k; const bool ok = k.prepare(s,rate) && process(k,huge);
        check("active EQ preserves linear finite samples far above full scale at "+std::to_string(int(rate)),ok && peak(huge) > 1e20 && peak(huge) <= before*1.000001e30,peak(huge));
        Stereo extreme{std::vector<float>(8192),std::vector<float>(8192)};
        for (std::size_t n = 0; n < extreme[0].size(); ++n)
        {
            extreme[0][n] = n%17 < 8 ? std::numeric_limits<float>::max() : -std::numeric_limits<float>::max();
            extreme[1][n] = -extreme[0][n];
        }
        K edge;
        check("active finite float maximum is not a fixed-ceiling limiter at "+std::to_string(int(rate)),edge.prepare(s,rate) && process(edge,extreme) && peak(extreme) > 1e30 && peak(extreme) <= std::numeric_limits<float>::max(),peak(extreme));
    }
    {
        const auto source = signal(12000,48000);
        const auto render = [&](std::size_t chunk, bool &ok)
        {
            K k; auto x = source; ok = k.prepare({},48000);
            const std::array<std::size_t,5> times{0,137,500,1500,4000};
            const std::array<S,5> settings{representative,S{-.8f,.4f,0,0,0,.6f},S{.1f,.2f,.3f,.4f,.5f,.6f},S{},S{1,-1,1,-1,1,-1}};
            std::size_t position = 0;
            for (std::size_t event = 0; event < times.size(); ++event)
            {
                ok = k.setSettings(settings[event]) && ok;
                const auto end = event+1 < times.size() ? times[event+1] : x[0].size();
                while (position < end)
                {
                    const auto count = std::min(chunk,end-position);
                    ok = k.process(x[0].data()+position,x[1].data()+position,count) && ok; position += count;
                }
            }
            return x;
        };
        bool firstRender = false,secondRender = false; const auto x = render(512,firstRender), y = render(113,secondRender);
        check("crossfades/latest-target queue are block-partition independent",firstRender && secondRender && sameBits(x,y) && peak(x) <= peak(source),maxDifference(x,y));
        K direct,fade; S s{}; s[0] = 1;
        float dl = 1,dr = 1,fl = 1,fr = 1;
        bool ok = direct.prepare(s,48000) && direct.process(&dl,&dr,1) && fade.prepare({},48000) && fade.setSettings(s) && fade.process(&fl,&fr,1);
        const double expected = (1.-1./960)+double(dl)/960;
        check("first edit sample uses convex 20ms fade not a sudden pad jump",ok && std::abs(double(fl)-expected) < 1e-7,std::abs(double(fl)-expected));
        {
            K queued,unchanged,reference;
            const S first{1,0,0,0,0,0}, latest{0,0,1,0,0,0};
            auto a = signal(4000,48000), b = a, expectedLatest = a;
            bool good = queued.prepare({},48000) && unchanged.prepare({},48000)
                && queued.setSettings(first) && unchanged.setSettings(first);
            good = queued.process(a[0].data(),a[1].data(),137) && unchanged.process(b[0].data(),b[1].data(),137) && good;
            good = queued.setSettings(latest) && good;
            good = queued.process(a[0].data()+137,a[1].data()+137,4000-137)
                && unchanged.process(b[0].data()+137,b[1].data()+137,4000-137) && good;
            double before = 0, after = 0;
            for (std::size_t n = 137; n < 960; ++n) before = std::max(before,std::abs(double(a[0][n])-b[0][n]));
            for (std::size_t n = 960; n < 1000; ++n) after = std::max(after,std::abs(double(a[0][n])-b[0][n]));
            good = reference.prepare(latest,48000) && reference.process(expectedLatest[0].data()+960,expectedLatest[1].data()+960,4000-960) && good;
            bool settled = true;
            for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 1920; n < 4000; ++n)
                settled = settled && std::bit_cast<std::uint32_t>(a[c][n]) == std::bit_cast<std::uint32_t>(expectedLatest[c][n]);
            check("latest queued target begins within20ms and settles to its own fixed bank",good && before == 0 && after > 1e-7 && settled,after);
        }
        Stereo silence{std::vector<float>(2048),std::vector<float>(2048)};
        fade.setSettings({}); fade.reset();
        auto neutral = signal(2048,48000); neutral[1][18] = -0.f; const auto copy = neutral;
        check("reset applies latest target with zero histories and exact neutral bits",process(fade,silence) && peak(silence) == 0 && process(fade,neutral) && sameBits(neutral,copy));
        K zero; s.fill(1); check("active zero input generates no signal",zero.prepare(s,48000) && process(zero,silence) && peak(silence) == 0);
    }
    {
        K kernel; bool ok = kernel.prepare(representative,48000);
        const auto saved = kernel.settings();
        for (float invalid : {1.00001f,-1.00001f,std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()})
        {
            auto bad = saved; bad[5] = invalid;
            check("invalid raw target rejected before canonical snapping",!kernel.setSettings(bad) && kernel.settings() == saved && !kernel.processingFailed() && !std::isfinite(K::headroomDb(bad,48000)));
        }
        for (double invalid : {0.,7999.,384001.,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()})
        { K k; check("invalid sample rate cannot prepare",!k.prepare({},invalid) && !k.isPrepared()); }
        S s{}; s[0] = .12349f; s[1] = -.87651f;
        check("normalized targets use exact declared .001 canonical grid",K::canonical(s)[0] == .123f && K::canonical(s)[1] == -.877f);
        check("invalid complex response requests return NaN",!std::isfinite(std::abs(K::response({},48000,-1))) && !std::isfinite(std::abs(K::response({},48000,24001))));
        auto bad = signal(256,48000); bad[1].back() = std::numeric_limits<float>::quiet_NaN();
        ok = !kernel.process(bad[0].data(),bad[1].data(),bad[0].size()) && peak(bad) == 0 && kernel.processingFailed() && ok;
        check("invalid final input clears full block and latches fault",ok);
        kernel.reset(); auto healthy = signal(256,48000);
        check("reset and edits cannot heal fault",!process(kernel,healthy) && peak(healthy) == 0 && !kernel.setSettings({}) && kernel.processingFailed());
        kernel.release(); check("release retains fault and successful preparation rearms",kernel.processingFailed() && kernel.prepare({},48000) && !kernel.processingFailed());
        healthy = signal(256,48000); check("rearmed processing accepts healthy PCM",process(kernel,healthy) && peak(healthy) > 0);
        check("empty prepared block accepts null pointers",kernel.process(nullptr,nullptr,0));
    }
    {
        // Interior and very small canonical controls matter for partial-fraction
        // conditioning; endpoint coverage alone does not exercise these cases.
        std::uint32_t random = 0x9625a12u;
        bool ok = true; double mostNegative = 0;
        for (double rate : {8000.,48000.,384000.}) for (int design = 0; design < 80; ++design)
        {
            S s{};
            for (std::size_t n = 0; n < s.size(); ++n)
            {
                random = random*1664525u+1013904223u;
                s[n] = design < 4 ? (n%2 ? 1.f : -1.f)*(.001f*float(design+1)) : float(int(random%2001)-1000)/1000;
            }
            const double pad = K::headroomDb(s,rate);
            mostNegative = std::min(mostNegative,pad);
            K k; auto pcm = signal(2048,rate); const double before = peak(pcm);
            ok = std::isfinite(pad) && pad < 0 && k.prepare(s,rate) && process(k,pcm) && peak(pcm) <= before && ok;
        }
        check("interior/tiny canonical target designs remain finite and bounded",ok,mostNegative);
    }
    const auto failures = std::count_if(cases.begin(),cases.end(),[](const Case &c) { return !c.passed; });
    std::ostringstream out;
    out << std::setprecision(17) << "{\"audioStreamsStarted\":false,\"count\":" << cases.size() << ",\"failed\":" << failures
        << ",\"mostConservativeEndpointPadDb\":" << minimumPad << ",\"worstComplexResponseError\":" << worstResponseError
        << ",\"maximumAdversarialSamplePeak\":" << maximumAdversaryPeak << ",\"cases\":[";
    for (std::size_t n = 0; n < cases.size(); ++n)
    {
        const auto &c = cases[n]; if (n) out << ',';
        out << "{\"name\":" << std::quoted(c.name) << ",\"passed\":" << (c.passed ? "true" : "false") << ",\"metric\":";
        if (std::isfinite(c.metric)) out << c.metric; else out << "null";
        out << '}';
    }
    out << "]}"; std::cout << out.str() << '\n';
    if (argc == 2) { std::ofstream file(argv[1],std::ios::binary); file << out.str(); file.flush(); if (!file) return 2; }
    return failures ? 1 : 0;
}
