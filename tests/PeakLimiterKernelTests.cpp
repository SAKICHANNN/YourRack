#include "audio/PeakLimiterKernel.h"
#if defined(AURA_PEAK_LIMITER_TEST_STANDALONE)
#include <iostream>
#else
#include <juce_core/juce_core.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace aura
{
namespace
{
using Stereo = std::array<std::vector<float>, 2>;
bool sameBits(const Stereo& left, const Stereo& right)
{
    if (left[0].size() != right[0].size() || left[1].size() != right[1].size()) return false;
    for (std::size_t c = 0; c < 2; ++c) for (std::size_t i = 0; i < left[c].size(); ++i)
        if (std::bit_cast<std::uint32_t>(left[c][i]) != std::bit_cast<std::uint32_t>(right[c][i])) return false;
    return true;
}
Stereo delayed(const Stereo& source, std::size_t latency)
{
    Stereo result;
    for (std::size_t c = 0; c < 2; ++c)
    {
        result[c].resize(source[c].size());
        for (std::size_t i = latency; i < source[c].size(); ++i) result[c][i] = source[c][i - latency];
    }
    return result;
}
void run(PeakLimiterKernel& limiter, Stereo& audio, bool variable)
{
    constexpr std::array<std::size_t, 8> packets{1,7,127,8192,31,509,256,17};
    std::size_t at = 0, packet = 0;
    while (at < audio[0].size())
    {
        const auto frames = std::min(variable ? packets[packet++ % packets.size()] : audio[0].size(), audio[0].size() - at);
        limiter.process(audio[0].data() + at, audio[1].data() + at, frames); at += frames;
    }
}
bool safe(const Stereo& audio, float ceilingDb)
{
    const float ceiling = static_cast<float>(std::pow(10., double(ceilingDb) / 20.));
    for (const auto& channel : audio) for (const auto sample : channel)
        if (!std::isfinite(sample) || std::abs(sample) > ceiling) return false;
    return true;
}
// Independent O(N*lookahead) reference: fresh input-window peak scans and
// direct sums of stored release envelopes, without either production deque/ring.
Stereo bruteForce(const Stereo& source, std::size_t latency, double rate, const PeakLimiterSettings& settings)
{
    const double ceiling = std::pow(10., double(settings.ceilingDb) / 20.);
    const float ceilingFloat = static_cast<float>(ceiling);
    const double pole = std::exp(-1000. / (double(settings.releaseMs) * rate));
    std::vector<double> envelope(source[0].size());
    double released = 1;
    Stereo output; for (auto& channel : output) channel.resize(source[0].size());
    for (std::size_t i = 0; i < source[0].size(); ++i)
    {
        const auto first = i >= latency ? i - latency : 0;
        double largest = 0;
        for (auto j = first; j <= i; ++j)
            largest = std::max(largest, std::max(std::abs(double(source[0][j])), std::abs(double(source[1][j]))));
        const double target = largest > ceiling ? ceiling / largest : 1;
        released = released > target ? target : target + (released - target) * pole;
        envelope[i] = released;
        double sum = double(latency + 1 - (i - first + 1)); // zero-input prehistory has unity gain
        for (auto j = first; j <= i; ++j) sum += envelope[j];
        double gain = std::clamp(sum / double(latency + 1), 0., 1.);
        const double l = i >= latency ? source[0][i - latency] : 0;
        const double r = i >= latency ? source[1][i - latency] : 0;
        const double emittedPeak = std::max(std::abs(l), std::abs(r));
        if (emittedPeak > ceiling) gain = std::min(gain, ceiling / emittedPeak);
        output[0][i] = static_cast<float>(l * gain); output[1][i] = static_cast<float>(r * gain);
        const double peak = std::max(std::abs(double(output[0][i])), std::abs(double(output[1][i])));
        if (peak > ceilingFloat)
        {
            const double guard = double(std::nextafter(ceilingFloat, 0.f)) / peak;
            output[0][i] = static_cast<float>(double(output[0][i]) * guard);
            output[1][i] = static_cast<float>(double(output[1][i]) * guard);
        }
    }
    return output;
}
Stereo quietInput(std::size_t frames)
{
    Stereo audio; for (auto& channel : audio) channel.resize(frames);
    for (std::size_t i = 0; i < frames; ++i)
    {
        audio[0][i] = i % 19 == 0 ? -0.f : float(.12 * std::sin(.17 * i));
        audio[1][i] = i % 29 == 0 ? -0.f : float(.19 * std::cos(.23 * i));
    }
    return audio;
}
void writeFloat(std::array<std::uint8_t, PeakLimiterKernel::stateSize>& bytes, std::size_t offset, float value)
{
    const auto word = std::bit_cast<std::uint32_t>(value);
    for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = static_cast<std::uint8_t>(word >> (8 * i));
}

struct Results
{
    struct Case { std::string name; bool passed; };
    std::vector<Case> cases;
    int failed = 0;
    double maximumError = 0;
};

Results runChecks()
{
    Results results;
    auto& maximumError = results.maximumError;
    const auto check = [&](const std::string& name, bool passed)
    {
        results.cases.push_back({name, passed});
        results.failed += !passed;
    };
    const PeakLimiterSettings defaults;
    PeakLimiterKernel empty;
    Stereo defensive{{std::vector<float>(17,1.f),std::vector<float>(17,-1.f)}}; run(empty, defensive, true);
    check("unprepared clears both channels and reports zero latency/meter", safe(defensive,-12) && defensive[0][0] == 0
        && defensive[1][0] == 0 && !empty.isPrepared() && empty.latencyFrames() == 0 && empty.gainReductionDb() == 0);
    check("settings require a prepared processing owner", !empty.setSettings(defaults));
    // 88.2/96 kHz whole-chain 4x now reaches 352.8/384 kHz. Qualify
    // sample-peak bounds and the independent queue/3 ms delay oracle there.
    for (const auto rate : internalProcessingSampleRates)
    {
        const auto latency = (rate * 3u + 999u) / 1000u;
        const auto label = std::to_string(rate);
        PeakLimiterKernel limiter;
        check("supported exact rate and ceil 3ms latency " + label, limiter.prepare(defaults, rate)
            && limiter.isPrepared() && limiter.latencyFrames() == latency);
        const auto quiet = quietInput(16001);
        auto output = quiet; run(limiter, output, true);
        check("below ceiling bit-exact delayed stereo including negative zero " + label,
            sameBits(output, delayed(quiet, latency)) && limiter.gainReductionDb() == 0);
        limiter.reset(); check("reset clears meter but retains declared latency " + label,
            limiter.gainReductionDb() == 0 && limiter.latencyFrames() == latency);
        auto freshQuiet = quiet; run(limiter, freshQuiet, false);
        check("reset cold output is exactly reproducible " + label, sameBits(output, freshQuiet));
        Stereo hot; for (auto& channel : hot) channel.resize(16001);
        for (std::size_t i = 0; i < hot[0].size(); ++i)
        {
            const double value = i < 2000 ? 3.0 : i < 8000 ? 7.0 * std::sin(.109 * i) : i < 12000 ? 1.75 : .02;
            hot[0][i] = float(value); hot[1][i] = float(-.25 * value);
        }
        // Unequal and equal neighboring impulses stress overlapping deadlines
        // and expiration across a run of identical peak requirements.
        for (const auto i : {std::size_t(0),std::size_t(1),std::size_t(256),std::size_t(7999),std::size_t(8000)})
        { hot[0][i] = std::numeric_limits<float>::max(); hot[1][i] = -std::numeric_limits<float>::max() * .5f; }
        hot[0][300] = 2; hot[1][300] = -.5f; hot[0][301] = 4; hot[1][301] = -1;
        const auto reference = bruteForce(hot, latency, rate, defaults);
        limiter.reset(); auto irregular = hot; run(limiter, irregular, true);
        const float blockMeter = limiter.gainReductionDb();
        limiter.reset(); auto whole = hot; run(limiter, whole, false);
        bool linked = true;
        for (std::size_t i = latency; i < hot[0].size(); ++i)
        {
            const double dryL = hot[0][i - latency], dryR = hot[1][i - latency];
            if (dryL != 0 && dryR != 0)
            {
                const double gl = irregular[0][i] / dryL, gr = irregular[1][i] / dryR;
                linked = linked && gl >= 0 && gr >= 0 && gl <= 1 && gr <= 1 && std::abs(gl - gr) <= 2e-7;
            }
            for (std::size_t c = 0; c < 2; ++c) maximumError = std::max(maximumError, std::abs(double(irregular[c][i]) - reference[c][i]));
        }
        check("adverse DC sine FLT_MAX impulses finite and ceiling bounded " + label, safe(irregular, defaults.ceilingDb));
        check("all packet partitions produce exact same PCM " + label, sameBits(irregular, whole));
        check("prepared min/average envelope agrees with independent full-window/direct-sum oracle " + label, maximumError <= 2 * std::numeric_limits<float>::epsilon());
        check("common gain preserves both-channel amplitude ratio " + label, linked);
        check("maximum last-call reduction meter finite and nonnegative " + label,
            std::isfinite(blockMeter) && blockMeter >= 0 && std::isfinite(limiter.gainReductionDb()) && limiter.gainReductionDb() > 0);
        limiter.process(nullptr, nullptr, 0);
        check("zero-frame call resets meter without touching latency " + label, limiter.gainReductionDb() == 0 && limiter.latencyFrames() == latency);

        limiter.reset(); Stereo dc{{std::vector<float>(latency + 100,3.f),std::vector<float>(latency + 100,-1.5f)}};
        run(limiter, dc, false);
        const auto ceiling = static_cast<float>(std::pow(10., double(defaults.ceilingDb) / 20.));
        check("equal DC peak attack reaches declared first emission deadline " + label,
            std::abs(dc[0][latency] - ceiling) <= 2 * std::numeric_limits<float>::epsilon()
            && std::abs(dc[1][latency] + .5f * ceiling) <= 2 * std::numeric_limits<float>::epsilon());
        check("meter reflects maximum linked DC attenuation " + label,
            std::abs(limiter.gainReductionDb() - (1 + 20 * std::log10(3.))) <= 1e-5);
        PeakLimiterSettings lower{-12,10}; check("live lower ceiling/release accepted " + label, limiter.setSettings(lower));
        Stereo lowered{{std::vector<float>(latency + 31,3.f),std::vector<float>(latency + 31,-1.5f)}};
        run(limiter, lowered, true);
        check("lowered live ceiling immediately protects already buffered audio " + label,
            safe(lowered, -12) && limiter.latencyFrames() == latency && lowered[0][0] > 0
            && std::abs(lowered[0][0] + 2 * lowered[1][0]) <= 2 * std::numeric_limits<float>::epsilon());
        PeakLimiterSettings raised{0,1000}; check("live raised ceiling/long release accepted " + label, limiter.setSettings(raised));
        Stereo released{{std::vector<float>(latency + 31,3.f),std::vector<float>(latency + 31,-1.5f)}};
        run(limiter, released, true);
        bool gradual = true; for (std::size_t i = 1; i < released[0].size(); ++i) gradual = gradual && released[0][i] >= released[0][i-1];
        check("release approaches permitted gain without boost or overshoot " + label,
            safe(released, 0) && gradual && released[0][0] >= lowered[0].back() && released[0].back() < 1);
        check("invalid live settings rejected atomically " + label,
            !limiter.setSettings({1,100}) && !limiter.setSettings({-1,9}) && !limiter.setSettings({-1,1001})
            && !limiter.setSettings({std::numeric_limits<float>::quiet_NaN(),100}));
        limiter.reset(); output = quiet; run(limiter, output, true);
        check("post-hot reset forgets old audio and attenuation " + label, sameBits(output, delayed(quiet,latency)) && limiter.gainReductionDb() == 0);
        limiter.release(); check("release clears preparation PDC and meter " + label, !limiter.isPrepared() && limiter.latencyFrames() == 0 && limiter.gainReductionDb() == 0);
        check("stopped reprepare reuses no old audio " + label, limiter.prepare(defaults, rate));
        output = quiet; run(limiter, output, true); check("reprepare below ceiling matches fresh delayed source " + label, sameBits(output,delayed(quiet,latency)));

        limiter.reset(); const std::size_t faultAt = latency + 20;
        Stereo broken{{std::vector<float>(3 * latency + 50,.1f),std::vector<float>(3 * latency + 50,-.2f)}};
        broken[0][faultAt] = std::numeric_limits<float>::quiet_NaN(); run(limiter,broken,true);
        bool coherent = true;
        for (std::size_t i = 0; i < broken[0].size(); ++i)
        {
            const bool silence = i < latency || (i >= faultAt && i <= faultAt + latency);
            coherent = coherent && broken[0][i] == (silence ? 0.f : .1f) && broken[1][i] == (silence ? 0.f : -.2f);
        }
        check("one nonfinite channel resets both histories and delay coherently " + label, coherent && safe(broken,-1));
        Stereo badFrames{{std::vector<float>(100,std::numeric_limits<float>::infinity()),std::vector<float>(100,.1f)}};
        run(limiter,badFrames,true); check("repeated nonfinite frames produce finite stereo silence " + label,
            safe(badFrames,-12) && std::all_of(badFrames[0].begin(),badFrames[0].end(),[](float v){return v==0;})
            && std::all_of(badFrames[1].begin(),badFrames[1].end(),[](float v){return v==0;}));
    }
    // Model a linked interleaved stream by feeding the independent stereo
    // oracle the per-frame peak and the individual channel under comparison.
    for (const auto channels : {1u, 6u, 8u})
    {
        constexpr auto rate = 48000u;
        constexpr auto latency = 144u;
        constexpr auto frames = 1600u;
        const auto label = std::to_string(channels) + " channels";
        BasicPeakLimiterKernel<std::allocator, 8> limiter;
        const bool prepared = limiter.prepare(defaults, rate, channels);
        check("interleaved preparation and 3ms delay, " + label,
            prepared && limiter.latencyFrames() == latency);
        if (!prepared)
            continue;

        std::vector<float> dry(frames * channels);
        for (std::size_t frame = 0; frame < frames; ++frame)
            for (std::size_t channel = 0; channel < channels; ++channel)
                dry[frame * channels + channel] = ((frame + channel) % 2 ? -.025f : .025f) * float(channel + 1);
        const auto render = [&](std::vector<float> pcm)
        {
            limiter.processInterleaved(pcm.data(), frames);
            return pcm;
        };

        auto hot = dry;
        hot[31 * channels + channels - 1] = -2.f;
        hot[132 * channels + (channels > 3 ? 3 : 0)] = 4.f;
        hot[500 * channels] = -3.f;
        const auto output = render(hot);
        const auto ceiling = static_cast<float>(std::pow(10., double(defaults.ceilingDb) / 20.));
        check("every interleaved sample stays within the ceiling, " + label,
            std::all_of(output.begin(), output.end(), [ceiling](float sample)
            { return std::isfinite(sample) && std::abs(sample) <= ceiling; }));

        Stereo oracleInput{{std::vector<float>(frames), std::vector<float>(frames)}};
        for (std::size_t frame = 0; frame < frames; ++frame)
            for (std::size_t channel = 0; channel < channels; ++channel)
                oracleInput[0][frame] = std::max(oracleInput[0][frame], std::abs(hot[frame * channels + channel]));
        double error = 0;
        for (std::size_t channel = 0; channel < channels; ++channel)
        {
            for (std::size_t frame = 0; frame < frames; ++frame)
                oracleInput[1][frame] = hot[frame * channels + channel];
            const auto reference = bruteForce(oracleInput, latency, rate, defaults);
            for (std::size_t frame = 0; frame < frames; ++frame)
                error = std::max(error, std::abs(double(output[frame * channels + channel]) - reference[1][frame]));
        }
        maximumError = std::max(maximumError, error);
        check("interleaved channel gains and timing match independent oracle, " + label,
            error <= 2 * std::numeric_limits<float>::epsilon());

        limiter.reset();
        std::vector<float> delayedDry(dry.size());
        const auto delayedSamples = latency * channels;
        std::copy_n(dry.begin(), dry.size() - delayedSamples, delayedDry.begin() + delayedSamples);
        check("interleaved reset restores exact delayed PCM below the ceiling, " + label,
            render(dry) == delayedDry);
    }
    // Earlier moderate peak must keep its deadline when a later larger peak
    // enters the lookahead. Old largest-only attack needed a 0.05223 gain jump.
    {
        PeakLimiterKernel limiter; limiter.prepare({-1,100},48000);
        Stereo source{{std::vector<float>(700,.1f),std::vector<float>(700,-.05f)}};
        source[0][64]=2; source[1][64]=-1;
        source[0][164]=4; source[1][164]=-2;
        auto output=source; run(limiter,output,true);
        double previous=double(output[0][limiter.latencyFrames()])/source[0][0];
        double maximumStep=0;
        for(std::size_t n=limiter.latencyFrames()+1;n<output[0].size();++n)
        {
            const double gain=double(output[0][n])/source[0][n-limiter.latencyFrames()];
            maximumStep=std::max(maximumStep,std::abs(gain-previous)); previous=gain;
        }
        check("earlier peak remains bounded without a last-moment gain step from a later larger peak",
            safe(output,-1) && maximumStep <= 1./double(limiter.latencyFrames()+1)+2e-7);
    }
    for (double rate : {0.,12345.,768000.,352800.5,std::nextafter(384000.,0.),48000.5,std::nextafter(48000.,0.),
                       std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()})
    {
        PeakLimiterKernel limiter; limiter.prepare(defaults,48000);
        check("unsupported prepare fails without historical prepared fallback", !limiter.prepare(defaults,rate) && !limiter.isPrepared() && limiter.latencyFrames()==0);
    }
    std::array<std::uint8_t,PeakLimiterKernel::stateSize> state{};
    check("default LMP1 encoder succeeds", PeakLimiterKernel::encodeState(defaults,state));
    const std::array<std::uint8_t,PeakLimiterKernel::stateSize> expected{'L','M','P','1',0,0,0x80,0xbf,0,0,0xc8,0x42};
    check("LMP1 exact twelve-byte little-endian settings without history", state == expected);
    PeakLimiterSettings decoded{-7,250}; check("valid state restores exactly", PeakLimiterKernel::decodeState(state.data(),state.size(),decoded) && decoded==defaults);
    for (const PeakLimiterSettings settings : {PeakLimiterSettings{-12,10},PeakLimiterSettings{0,1000},PeakLimiterSettings{-3.25f,123.5f}})
    {
        std::array<std::uint8_t,PeakLimiterKernel::stateSize> bytes{}; PeakLimiterSettings restored;
        check("finite boundary and fractional settings roundtrip exact", PeakLimiterKernel::encodeState(settings,bytes)
            && PeakLimiterKernel::decodeState(bytes.data(),bytes.size(),restored) && restored==settings);
    }
    for (int variant = 0; variant < 10; ++variant)
    {
        auto malformed = state;
        if (variant==0) malformed[3]='2';
        if (variant==1) writeFloat(malformed,4,-12.001f);
        if (variant==2) writeFloat(malformed,4,.001f);
        if (variant==3) writeFloat(malformed,4,std::numeric_limits<float>::quiet_NaN());
        if (variant==4) writeFloat(malformed,4,std::numeric_limits<float>::infinity());
        if (variant==5) writeFloat(malformed,8,9.99f);
        if (variant==6) writeFloat(malformed,8,1000.01f);
        if (variant==7) writeFloat(malformed,8,std::numeric_limits<float>::quiet_NaN());
        if (variant==8) writeFloat(malformed,8,std::numeric_limits<float>::infinity());
        decoded={-7,250}; const auto sentinel=decoded;
        check("malformed LMP1 rejects atomically " + std::to_string(variant),
            !PeakLimiterKernel::decodeState(variant==9?nullptr:malformed.data(),malformed.size(),decoded) && decoded==sentinel);
    }
    for (const auto length : {std::size_t(0),std::size_t(11),std::size_t(13)})
    {
        decoded={-7,250}; check("LMP1 suffix and truncated sizes reject without publishing", !PeakLimiterKernel::decodeState(state.data(),length,decoded) && decoded==PeakLimiterSettings{-7,250});
    }
    auto unchanged=state;
    check("invalid state encode preserves output", !PeakLimiterKernel::encodeState({0,0},unchanged) && unchanged==state);
    check("invalid settings prevent preparation", !empty.prepare({-13,100},48000) && !empty.prepare({0,1001},48000) && !empty.isPrepared());
    return results;
}
}

#if !defined(AURA_PEAK_LIMITER_TEST_STANDALONE)
juce::var runPeakLimiterKernelTests()
{
    const auto checks = runChecks();
    juce::Array<juce::var> cases;
    for (const auto& test : checks.cases)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty("name", juce::String(test.name));
        item->setProperty("passed", test.passed);
        cases.add(juce::var(item));
    }
    auto* result = new juce::DynamicObject();
    result->setProperty("count", cases.size());
    result->setProperty("failed", checks.failed);
    result->setProperty("cases", juce::var(cases));
    result->setProperty("maximumError", checks.maximumError);
    result->setProperty("claimLimit", "Sample-peak PCM, latency, state and queue reference checks at the supported stereo rates, plus 48 kHz interleaved mono, 5.1 and 7.1. No true-peak, listening, hardware, allocation or real-time deadline qualification.");
    return juce::var(result);
}
#endif
}

#if defined(AURA_PEAK_LIMITER_TEST_STANDALONE)
int main()
{
    const auto checks = aura::runChecks();
    for (const auto& test : checks.cases)
        if (!test.passed)
            std::cerr << "FAIL: " << test.name << '\n';
    std::cout << checks.cases.size() << " checks, " << checks.failed
              << " failed, maximum absolute PCM error " << checks.maximumError << '\n';
    return checks.failed == 0 ? 0 : 1;
}
#endif
