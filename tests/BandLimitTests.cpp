#include "audio/BandLimitProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/ProcessGraph.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

namespace aura
{
namespace
{
using Stereo = std::array<std::vector<float>, 2>;
struct Reference
{
    struct Section { std::array<double, 3> b{1, 0, 0}, a{1, 0, 0}; };
    std::vector<Section> sections;
    std::array<std::vector<std::array<double, 4>>, 2> histories;
    Reference(const BandLimitSettings& settings, double rate)
    {
        const auto append = [&](bool highPass, float target, int slope)
        {
            const int order = slope / 6;
            const double k = 1 / std::tan(std::numbers::pi_v<double> * std::min(double(target), .45 * rate) / rate);
            for (int j = order / 2 - 1; j >= 0; --j)
            {
                // Independent normalized analogue Butterworth pole pairs,
                // then s=k(1-z^-1)/(1+z^-1). No producer Q/coefficient calls.
                const auto pole = std::polar(1., std::numbers::pi_v<double> * (2 * j + 1 + order) / (2 * order));
                const double damping = -2 * pole.real();
                Section s;
                s.a = {k * k + damping * k + 1, 2 * (1 - k * k), k * k - damping * k + 1};
                s.b = highPass ? std::array<double, 3>{k * k, -2 * k * k, k * k} : std::array<double, 3>{1, 2, 1};
                const auto a0 = s.a[0];
                for (std::size_t i = 0; i < 3; ++i) { s.a[i] /= a0; s.b[i] /= a0; }
                sections.push_back(s);
            }
        };
        if (settings.lowCutEnabled) append(true, settings.lowCutHz, settings.lowCutSlope);
        if (settings.highCutEnabled) append(false, settings.highCutHz, settings.highCutSlope);
        for (auto& history : histories) history.resize(sections.size());
    }
    double tick(std::size_t channel, double x)
    {
        for (std::size_t i = 0; i < sections.size(); ++i)
        {
            auto& h = histories[channel][i]; const auto& s = sections[i];
            const double y = s.b[0] * x + s.b[1] * h[0] + s.b[2] * h[1] - s.a[1] * h[2] - s.a[2] * h[3];
            h = {x, h[0], y, h[2]}; x = y;
        }
        return x;
    }
    void clear(std::size_t channel) { for (auto& h : histories[channel]) h = {}; }
};
Stereo source(std::size_t frames)
{
    Stereo audio; for (auto& channel : audio) channel.resize(frames);
    for (std::size_t i = 0; i < frames; ++i)
    {
        audio[0][i] = float(.04 * std::sin(.013 * i) + .02 * std::cos(.107 * i) + (i == 3 ? .1 : 0));
        audio[1][i] = float(.035 * std::cos(.031 * i) - .025 * std::sin(.291 * i) - (i == 17 ? .07 : 0));
    }
    return audio;
}
void runRange(BandLimitKernel& kernel, Stereo& audio, std::size_t first, std::size_t last, bool split = true)
{
    constexpr std::array<std::size_t, 7> chunks{1, 7, 127, 4096, 31, 509, 17}; std::size_t block = 0;
    while (first < last)
    {
        const auto frames = std::min(split ? chunks[block++ % chunks.size()] : last - first, last - first);
        kernel.process(audio[0].data() + first, audio[1].data() + first, frames); first += frames;
    }
}
void run(BandLimitKernel& kernel, Stereo& audio, bool split = true) { runRange(kernel, audio, 0, audio[0].size(), split); }
bool sameBits(const Stereo& a, const Stereo& b)
{
    for (std::size_t ch = 0; ch < 2; ++ch)
        if (a[ch].size() != b[ch].size() || std::memcmp(a[ch].data(), b[ch].data(), a[ch].size() * sizeof(float)) != 0) return false;
    return true;
}
double difference(const Stereo& a, const Stereo& b)
{
    double maximum = 0;
    for (std::size_t ch = 0; ch < 2; ++ch) for (std::size_t i = 0; i < a[ch].size(); ++i)
    {
        if (!std::isfinite(a[ch][i]) || !std::isfinite(b[ch][i])) return std::numeric_limits<double>::infinity();
        maximum = std::max(maximum, std::abs(double(a[ch][i]) - b[ch][i]));
    }
    return maximum;
}
Stereo reference(const Stereo& input, const BandLimitSettings& settings, double rate)
{
    auto output = input; Reference filter(settings, rate);
    for (std::size_t i = 0; i < input[0].size(); ++i) for (std::size_t ch = 0; ch < 2; ++ch)
        output[ch][i] = float(filter.tick(ch, input[ch][i]));
    return output;
}
double analogueDb(const BandLimitSettings& settings, double rate, double hz)
{
    double db = 0;
    const double warped = std::tan(std::numbers::pi_v<double> * hz / rate);
    if (settings.lowCutEnabled)
        db -= 10 * std::log10(1 + std::pow(std::tan(std::numbers::pi_v<double> * std::min(double(settings.lowCutHz), .45 * rate) / rate) / warped, settings.lowCutSlope / 3));
    if (settings.highCutEnabled)
        db -= 10 * std::log10(1 + std::pow(warped / std::tan(std::numbers::pi_v<double> * std::min(double(settings.highCutHz), .45 * rate) / rate), settings.highCutSlope / 3));
    return db;
}
void configure(BandLimitProcessor& p, const BandLimitSettings& settings)
{
    p.setParameterPlain("lowCutEnabled", settings.lowCutEnabled ? 1.f : 0.f);
    p.setParameterPlain("highCutEnabled", settings.highCutEnabled ? 1.f : 0.f);
    p.setParameterPlain("lowCutHz", settings.lowCutHz); p.setParameterPlain("highCutHz", settings.highCutHz);
    p.setParameterPlain("lowCutSlope", float(settings.lowCutSlope)); p.setParameterPlain("highCutSlope", float(settings.highCutSlope));
}
void run(BandLimitProcessor& p, Stereo& audio)
{
    juce::MidiBuffer midi; constexpr std::array<std::size_t, 5> chunks{1, 17, 509, 127, 31};
    std::size_t first = 0, block = 0;
    while (first < audio[0].size())
    {
        const auto frames = std::min(chunks[block++ % chunks.size()], audio[0].size() - first);
        float* pointers[]{audio[0].data() + first, audio[1].data() + first};
        juce::AudioBuffer<float> view(pointers, 2, int(frames)); p.processBlock(view, midi); first += frames;
    }
}
Stereo runGraph(ProcessGraph& graph, const Stereo& input)
{
    Stereo output; for (auto& channel : output) channel.resize(input[0].size());
    std::size_t first = 0; constexpr std::size_t block = 127;
    while (first < input[0].size())
    {
        const auto frames = std::min(block, input[0].size() - first);
        const float* in[]{input[0].data() + first, input[1].data() + first};
        float* out[]{output[0].data() + first, output[1].data() + first};
        graph.process(in, 2, out, 2, int(frames)); first += frames;
    }
    return output;
}
void writeLE(std::array<std::uint8_t, BandLimitKernel::stateSize>& bytes, std::size_t offset, std::uint32_t value)
{ for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = std::uint8_t(value >> (8 * i)); }
}

juce::var runBandLimitTests()
{
    juce::Array<juce::var> cases; int failed = 0; double maximumPcmError = 0, maximumResponseError = 0;
    const auto check = [&](const juce::String& name, bool passed, double metric = 0, double limit = 0)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("metric", metric); item->setProperty("limit", limit); cases.add(juce::var(item)); failed += !passed;
    };
    const auto pcm = source(2049);
    for (const auto rate : internalProcessingSampleRates)
    {
        const auto suffix = " at " + juce::String(rate);
        for (const int mode : {1, 2, 3}) for (const int lowSlope : {12, 24, 48}) for (const int highSlope : {12, 24, 48})
        {
            if ((mode == 1 && highSlope != 12) || (mode == 2 && lowSlope != 12)) continue;
            for (const bool boundary : {false, true})
            {
                const BandLimitSettings settings{mode != 2, mode != 1, boundary ? 20.f : 1000.f,
                    boundary ? 20000.f : 7000.f, lowSlope, highSlope};
                const auto label = suffix + " mode" + juce::String(mode) + " slope" + juce::String(lowSlope) + "/" + juce::String(highSlope)
                    + (boundary ? " limits" : " nominal");
                BandLimitKernel kernel; auto actual = pcm;
                const bool prepared = kernel.prepare(settings, rate); run(kernel, actual);
                const auto expected = reference(pcm, settings, rate); const auto error = difference(actual, expected);
                maximumPcmError = std::max(maximumPcmError, error);
                check("SOS PCM against independent analogue BLT DF1" + label, prepared && error <= 1e-6, error, 1e-6);
                kernel.reset(); auto whole = pcm; run(kernel, whole, false);
                check("Static partition and reset exactness" + label, sameBits(actual, whole));
                double responseError = 0;
                for (const double frequency : {10., 20., 100., 1000., 5000., 10000., 20000.})
                {
                    const double delta = std::abs(BandLimitKernel::responseDb(settings, rate, frequency) - analogueDb(settings, rate, frequency));
                    responseError = std::max(responseError, std::isfinite(delta) ? delta : std::numeric_limits<double>::infinity());
                }
                maximumResponseError = std::max(maximumResponseError, responseError);
                check("Warped analogue Butterworth amplitude including correct order Qs" + label,
                    std::isfinite(responseError) && responseError <= 1e-5, responseError, 1e-5);
                if (mode != 3)
                {
                    const double corner = BandLimitKernel::effectiveFrequency(mode == 1 ? settings.lowCutHz : settings.highCutHz, rate);
                    const double cornerError = std::abs(BandLimitKernel::responseDb(settings, rate, corner) + 10 * std::log10(2.));
                    check("Minus 3.0103 dB corner for each single-ended order" + label, cornerError <= 1e-5, cornerError, 1e-5);
                }
            }
        }
        const BandLimitSettings crossing{true, true, 12000, 400, 48, 24}; BandLimitKernel crossed; auto crossedAudio = pcm;
        const bool crossedPrepared = crossed.prepare(crossing, rate); run(crossed, crossedAudio);
        check("Crossed cutoff controls retain defined cascaded response" + suffix,
            crossedPrepared && difference(crossedAudio, reference(pcm, crossing, rate)) <= 1e-6);
        check("Effective frequency explicitly reports 0.45Fs cap" + suffix,
            BandLimitKernel::effectiveFrequency(20000, rate) == std::min(20000., .45 * rate));

        const std::size_t fade = rate / 50u, offStart = 2 * fade + 17;
        const BandLimitSettings a{}, b{true, false, 800, 18000, 48, 12},
            superseded{false, true, 20, 3000, 12, 24}, latest{true, true, 100, 6500, 24, 48};
        const auto editSource = source(4 * fade + 53);
        const auto edits = [&](bool split)
        {
            BandLimitKernel k; k.prepare(a, rate); auto audio = editSource;
            k.setSettings(b); runRange(k, audio, 0, fade / 4, split);
            k.setSettings(superseded); runRange(k, audio, fade / 4, fade / 2, split);
            k.setSettings(latest); runRange(k, audio, fade / 2, offStart, split);
            k.setSettings(a); runRange(k, audio, offStart, audio[0].size(), split); return audio;
        };
        const auto edited = edits(true), whole = edits(false); auto expectedEdits = editSource;
        Reference start(a, rate), firstTarget(b, rate), lastTarget(latest, rate);
        for (std::size_t i = 0; i < editSource[0].size(); ++i) for (std::size_t ch = 0; ch < 2; ++ch)
        {
            const double input = editSource[ch][i]; double value;
            if (i < fade)
            { const double w = double(i + 1) / fade; value = (1 - w) * start.tick(ch, input) + w * firstTarget.tick(ch, input); }
            else if (i < 2 * fade)
            { const double w = double(i - fade + 1) / fade; value = (1 - w) * firstTarget.tick(ch, input) + w * lastTarget.tick(ch, input); }
            else if (i < offStart) value = lastTarget.tick(ch, input);
            else if (i < offStart + fade)
            { const double w = double(i - offStart + 1) / fade; value = (1 - w) * lastTarget.tick(ch, input) + w * input; }
            else value = input;
            expectedEdits[ch][i] = float(value);
        }
        const double editError = difference(edited, expectedEdits); maximumPcmError = std::max(maximumPcmError, editError);
        check("20ms fixed-bank edits adopt only latest queued target then settle off" + suffix, editError <= 1e-6, editError, 1e-6);
        check("Identical edit sample boundaries give callback-partition invariant PCM" + suffix, sameBits(edited, whole));
        bool warmOffExact = true;
        for (std::size_t ch = 0; ch < 2; ++ch) for (std::size_t i = offStart + fade; i < edited[ch].size(); ++i)
            warmOffExact = warmOffExact && std::bit_cast<std::uint32_t>(edited[ch][i]) == std::bit_cast<std::uint32_t>(editSource[ch][i]);
        check("Warm off resumes exact source bits after fade" + suffix, warmOffExact);
        BandLimitKernel reset; reset.prepare(a, rate); reset.setSettings(b); auto prefix = source(fade / 3); run(reset, prefix);
        reset.setSettings(latest); reset.reset(); auto afterReset = pcm; run(reset, afterReset);
        check("Reset adopts latest pending target with fresh histories" + suffix, difference(afterReset, reference(pcm, latest, rate)) <= 1e-6);

        BandLimitKernel fault, clean; fault.prepare(latest, rate); clean.prepare(latest, rate);
        auto damaged = source(1025), cleanAudio = damaged, original = damaged;
        damaged[0][73] = std::numeric_limits<float>::quiet_NaN(); damaged[0][129] = std::numeric_limits<float>::infinity();
        damaged[0][201] = -std::numeric_limits<float>::infinity(); run(fault, damaged); run(clean, cleanAudio);
        Reference faultOracle(latest, rate); auto faultExpected = original;
        for (std::size_t i = 0; i < damaged[0].size(); ++i)
        {
            if (i == 73 || i == 129 || i == 201) { faultOracle.clear(0); faultExpected[0][i] = 0; }
            else faultExpected[0][i] = float(faultOracle.tick(0, original[0][i]));
            faultExpected[1][i] = float(faultOracle.tick(1, original[1][i]));
        }
        check("Nonfinite input clears affected history and preserves other channel" + suffix,
            difference(damaged, faultExpected) <= 1e-6 && std::memcmp(damaged[1].data(), cleanAudio[1].data(), damaged[1].size() * sizeof(float)) == 0);
        auto silence = pcm; std::fill(silence[1].begin(), silence[1].end(), 0.f); fault.reset(); run(fault, silence);
        check("No signal crosses between independent channel histories" + suffix,
            std::all_of(silence[1].begin(), silence[1].end(), [](float value) { return value == 0; }));
        for (const bool lowActive : {true, false})
        {
            BandLimitSettings initial{lowActive, !lowActive, 80, 12000, 48, 24};
            BandLimitKernel untouched, noOp; untouched.prepare(initial, rate); noOp.prepare(initial, rate);
            auto expected = pcm, actual = pcm;
            runRange(untouched, expected, 0, 2048); runRange(noOp, actual, 0, 2048);
            auto changed = initial;
            if (lowActive) { changed.highCutHz = 6000; changed.highCutSlope = 48; }
            else { changed.lowCutHz = 1000; changed.lowCutSlope = 12; }
            noOp.setSettings(changed);
            runRange(untouched, expected, 2048, pcm[0].size()); runRange(noOp, actual, 2048, pcm[0].size());
            check(juce::String(lowActive ? "Disabled LP edits retain active HP history" : "Disabled HP edits retain active LP history") + suffix,
                sameBits(expected, actual));
        }
        {
            BandLimitKernel untouched, noOp; untouched.prepare(a, rate); noOp.prepare(a, rate);
            auto expected = source(3 * fade + 31), actual = expected;
            untouched.setSettings(b); noOp.setSettings(b);
            runRange(untouched, expected, 0, fade / 2); runRange(noOp, actual, 0, fade / 2);
            auto sameTarget = b; sameTarget.highCutHz = 7777; sameTarget.highCutSlope = 48;
            noOp.setSettings(sameTarget);
            runRange(untouched, expected, fade / 2, expected[0].size()); runRange(noOp, actual, fade / 2, actual[0].size());
            check("Equivalent queued target does not cold-start another fade" + suffix, sameBits(expected, actual));
        }
        {
            BandLimitKernel emptyCall, control; emptyCall.prepare(a, rate); control.prepare(a, rate);
            emptyCall.setSettings(b); emptyCall.process(nullptr, nullptr, 0);
            emptyCall.setSettings(latest); control.setSettings(latest);
            auto first = pcm, second = pcm; run(emptyCall, first); run(control, second);
            check("Empty callbacks do not start a stale target fade" + suffix, sameBits(first, second));
        }
    }

    {
        BandLimitSettings initial{true,true,80,20000,48,24}; BandLimitKernel edited, control;
        edited.prepare(initial,44100); control.prepare(initial,44100); auto actual=source(8192), expected=actual;
        runRange(edited,actual,0,2048); runRange(control,expected,0,2048); initial.highCutHz=19845; edited.setSettings(initial);
        runRange(edited,actual,2048,actual[0].size()); runRange(control,expected,2048,expected[0].size());
        check("Different targets with identical capped cutoff preserve both warm histories",sameBits(actual,expected));
    }

    const std::array<std::uint32_t, 12> unityBits{0, 0x80000000u, 1, 0x80000001u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0xff7fffffu};
    Stereo exact; for (auto& ch : exact) for (const auto bits : unityBits) ch.push_back(std::bit_cast<float>(bits));
    BandLimitProcessor off; off.prepareToPlay(48000, 1); auto unchanged = exact; run(off, unchanged);
    check("Cold off adapter preserves every finite float bit including signed zero and subnormals", sameBits(exact, unchanged));
    configure(off, {true, true, 1000, 7000, 48, 24}); auto warm = source(2100); run(off, warm);
    configure(off, {}); warm = source(2100); run(off, warm); unchanged = exact; run(off, unchanged);
    check("Warm disabled adapter preserves every finite float bit", sameBits(exact, unchanged));
    off.setParameterPlain("lowCutHz", 1234); unchanged = exact; run(off, unchanged);
    check("Edits of disabled controls preserve exact unity during fade", sameBits(exact, unchanged));

    {
        const BandLimitSettings settings{false, true, 20, 1000, 12, 12}; BandLimitKernel fault, control;
        fault.prepare(settings, 48000); control.prepare(settings, 48000);
        Stereo huge; for (auto& ch : huge) ch.resize(512, .01f);
        std::fill(huge[0].begin(), huge[0].end(), std::numeric_limits<float>::max());
        auto clean = huge; std::fill(clean[0].begin(), clean[0].end(), 0.f); run(fault, huge); run(control, clean);
        std::size_t firstFault = huge[0].size(); bool finite = true;
        for (std::size_t i = 0; i < huge[0].size(); ++i)
        { finite = finite && std::isfinite(huge[0][i]); if (huge[0][i] == 0 && firstFault == huge[0].size()) firstFault = i; }
        bool freshHistory = false;
        if (firstFault + 1 < huge[0].size())
        {
            BandLimitKernel fresh; fresh.prepare(settings, 48000);
            Stereo tail; for (auto& ch : tail) ch.resize(huge[0].size() - firstFault - 1, .01f);
            std::fill(tail[0].begin(), tail[0].end(), std::numeric_limits<float>::max()); run(fresh, tail);
            freshHistory = std::memcmp(tail[0].data(), huge[0].data() + firstFault + 1, tail[0].size() * sizeof(float)) == 0;
        }
        check("Unrepresentable step overshoot emits zero and restarts affected histories", finite && firstFault < huge[0].size() && freshHistory);
        check("Overflow recovery preserves other channel PCM", std::memcmp(huge[1].data(), clean[1].data(), huge[1].size() * sizeof(float)) == 0);
    }

    const BandLimitSettings golden{true, true, 1000, 12000, 24, 48};
    std::array<std::uint8_t, BandLimitKernel::stateSize> state{};
    const std::array<std::uint8_t, BandLimitKernel::stateSize> goldenBytes{'B','L','M','1',3,0,0,0,
        0,0,0x7a,0x44,0,0x80,0x3b,0x46,24,0,0,0,48,0,0,0};
    check("BLM1 exact 24-byte little-endian golden state", BandLimitKernel::encodeState(golden, state) && state == goldenBytes);
    BandLimitSettings decoded;
    check("BLM1 restores all controls", BandLimitKernel::decodeState(state.data(), state.size(), decoded) && decoded == golden);
    for (int variant = 0; variant < 14; ++variant)
    {
        auto bad = state;
        if (variant == 0) bad[3] = '2';
        if (variant == 1) writeLE(bad, 4, 4);
        if (variant == 2) writeLE(bad, 4, 0x80000000u);
        if (variant >= 3 && variant <= 6) writeLE(bad, 8, std::bit_cast<std::uint32_t>(variant == 3 ? 19.f : variant == 4 ? 20001.f : variant == 5 ? 1000.5f : std::numeric_limits<float>::quiet_NaN()));
        if (variant >= 7 && variant <= 9) writeLE(bad, 12, std::bit_cast<std::uint32_t>(variant == 7 ? 19.f : variant == 8 ? 20001.f : std::numeric_limits<float>::infinity()));
        if (variant == 10) writeLE(bad, 16, 18);
        if (variant == 11) writeLE(bad, 20, 0);
        if (variant == 12) writeLE(bad, 20, 0xffffffffu);
        decoded = golden; check("Malformed state rejects atomically " + juce::String(variant),
            !BandLimitKernel::decodeState(variant == 13 ? nullptr : bad.data(), bad.size(), decoded) && decoded == golden);
    }
    for (const auto size : {std::size_t(0), std::size_t(23), std::size_t(25)})
    { decoded = golden; check("State length rejects without output change", !BandLimitKernel::decodeState(state.data(), size, decoded) && decoded == golden); }
    auto invalidSettings = golden; invalidSettings.lowCutHz = 20.5f; auto priorBytes = state;
    check("Invalid encode preserves prior bytes", !BandLimitKernel::encodeState(invalidSettings, priorBytes) && priorBytes == state);
    BandLimitKernel valid, rejected; valid.prepare(golden, 48000); rejected.prepare(golden, 48000);
    auto prefixA = pcm, prefixB = pcm; run(valid, prefixA); run(rejected, prefixB);
    check("Invalid live settings reject", !rejected.setSettings(invalidSettings));
    auto tailA = pcm, tailB = pcm; run(valid, tailA); run(rejected, tailB);
    check("Rejected target preserves exact continuation", sameBits(tailA, tailB));
    for (const double rate : {0., 8000., 48000.5, 352800.5, std::nextafter(384000., 0.), 768000.,
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
    {
        rejected.prepare({}, 48000); const bool refused = !rejected.prepare({}, rate); auto silent = pcm; run(rejected, silent);
        check("Unsupported rate releases old preparation", refused && !rejected.isPrepared()
            && std::all_of(silent[0].begin(), silent[0].end(), [](float value) { return value == 0; })
            && std::isnan(BandLimitKernel::responseDb({}, rate, 1000)));
    }
    check("Invalid response arguments return NaN", std::isnan(BandLimitKernel::responseDb(invalidSettings, 48000, 1000))
        && std::isnan(BandLimitKernel::responseDb({}, 48000, -1)) && std::isnan(BandLimitKernel::responseDb({}, 48000, 24001)));
    check("Stop-band endpoints are negative infinity and unity endpoints are zero",
        BandLimitKernel::responseDb({true,false,1000,20000,48,12},48000,0) == -std::numeric_limits<double>::infinity()
        && BandLimitKernel::responseDb({false,true,20,1000,12,48},48000,24000) == -std::numeric_limits<double>::infinity()
        && BandLimitKernel::responseDb({},48000,0) == 0 && BandLimitKernel::responseDb({},48000,24000) == 0);

    BandLimitProcessor producer, consumer; configure(producer, golden); juce::MemoryBlock bytes;
    producer.getStateInformation(bytes); consumer.setStateInformation(bytes.getData(), int(bytes.getSize()));
    check("Actual processor saves and restores canonical BLM1", producer.stateSaveSucceeded() && consumer.stateWasAccepted()
        && bytes == juce::MemoryBlock(goldenBytes.data(), goldenBytes.size()) && consumer.settings() == golden);
    bool stable = true;
    for (int cycle = 0; cycle < 10; ++cycle)
    { consumer.getStateInformation(bytes); consumer.setStateInformation(bytes.getData(), int(bytes.getSize())); stable = stable && bytes == juce::MemoryBlock(goldenBytes.data(), goldenBytes.size()) && consumer.stateWasAccepted(); }
    check("Repeated processor state cycles retain exact bytes", stable);
    auto badState = goldenBytes; badState[4] = 4; consumer.setStateInformation(badState.data(), int(badState.size()));
    check("Invalid processor state preserves every control", !consumer.stateWasAccepted() && consumer.settings() == golden);
    check("Native controls reject unknown, fractional, invalid boolean and slope values", consumer.getParameters().size() == 6
        && !consumer.setParameterPlain("unknown", 0) && !consumer.setParameterPlain("lowCutEnabled", .5f)
        && !consumer.setParameterPlain("highCutEnabled", std::numeric_limits<float>::quiet_NaN())
        && !consumer.setParameterPlain("lowCutHz", 19) && !consumer.setParameterPlain("highCutHz", 20001)
        && !consumer.setParameterPlain("lowCutHz", 1234.5f) && !consumer.setParameterPlain("lowCutSlope", 18)
        && !consumer.setParameterPlain("highCutSlope", 1)
        && !consumer.setParameterPlain("lowCutSlope", std::numeric_limits<float>::infinity())
        && dynamic_cast<juce::AudioParameterChoice*>(consumer.getParameters()[4]));
    for (const double rate : {48000., 192000., 384000.})
    {
        producer.prepareToPlay(rate, 127); consumer.prepareToPlay(rate, 127); auto a = pcm, b = pcm; run(producer, a); run(consumer, b);
        BandLimitKernel portable; portable.prepare(golden, rate); auto c = pcm; run(portable, c);
        check("Adapter state reload and portable PCM agree at " + juce::String(int(rate)), producer.isPrepared() && consumer.isPrepared()
            && producer.sampleRate() == rate && producer.getLatencySamples() == 0 && sameBits(a, b) && sameBits(a, c));
    }
    auto* rawBoolean = dynamic_cast<juce::AudioParameterBool*>(consumer.getParameters()[0]);
    if (rawBoolean) rawBoolean->setValueNotifyingHost(.5f);
    consumer.getStateInformation(bytes); auto invalidAudio = pcm; run(consumer, invalidAudio);
    check("Invalid raw boolean fails capture and processing closed", rawBoolean && !consumer.stateSaveSucceeded()
        && bytes.getSize() == 0 && std::all_of(invalidAudio[0].begin(), invalidAudio[0].end(), [](float value) { return value == 0; }));
    consumer.setStateInformation(goldenBytes.data(), int(goldenBytes.size()));
    auto* rawFrequency = dynamic_cast<juce::AudioParameterFloat*>(consumer.getParameters()[2]);
    if (rawFrequency) rawFrequency->setValueNotifyingHost(std::numeric_limits<float>::quiet_NaN());
    consumer.getStateInformation(bytes); invalidAudio = pcm; run(consumer, invalidAudio);
    check("Nonfinite raw frequency fails capture and processing closed", rawFrequency && !consumer.stateSaveSucceeded() && bytes.getSize() == 0
        && std::all_of(invalidAudio[0].begin(), invalidAudio[0].end(), [](float value) { return value == 0; }));
    consumer.setStateInformation(goldenBytes.data(), int(goldenBytes.size()));
    auto* rawChoice = dynamic_cast<juce::AudioParameterChoice*>(consumer.getParameters()[4]);
    if (rawChoice) rawChoice->setValueNotifyingHost(.7f);
    check("Choice automation resolves to actual slope rather than choice index", rawChoice && consumer.settings().lowCutSlope == 24);
    consumer.setStateInformation(goldenBytes.data(), int(goldenBytes.size())); consumer.prepareToPlay(48000, 0);
    check("Zero maximum callback size refuses preparation", !consumer.isPrepared());
    consumer.prepareToPlay(48000, 127); consumer.releaseResources(); auto released = pcm; run(consumer, released);
    check("Release clears output and rate", !consumer.isPrepared() && consumer.sampleRate() == 0
        && std::all_of(released[0].begin(), released[0].end(), [](float value) { return value == 0; }));
    consumer.prepareToPlay(48000, 127); juce::AudioBuffer<float> mono(1, 31); mono.clear(); mono.setSample(0, 0, 1); juce::MidiBuffer midi;
    consumer.processBlock(mono, midi); check("Nonstereo input fails closed", mono.getMagnitude(0, 31) == 0);
    check("IIR has zero PDC and no finite settling promise", consumer.getLatencySamples() == 0 && std::isinf(consumer.getTailLengthSeconds()));

    {
        PluginLibrary library; const auto* descriptor = PluginLibrary::findBuiltin("band-limit");
        auto graph = std::make_unique<ProcessGraph>(); auto restored = std::make_unique<ProcessGraph>();
        graph->protection = false; auto slot = library.builtin("band-limit");
        auto* processor = slot ? dynamic_cast<BandLimitProcessor*>(slot->processor.get()) : nullptr;
        check("Registry supplies separate band-limit v1 identity", descriptor && descriptor->version == 1 && processor);
        if (processor)
        {
            configure(*processor, golden); graph->lanes[0]->slots.push_back(std::move(slot)); juce::String error;
            const auto document = graph->session(&error); const auto serialized = juce::JSON::toString(document);
            const bool loaded = error.isEmpty() && restored->loadSession(juce::JSON::parse(serialized), library).isEmpty() && !restored->hasMissing();
            const bool prepared = loaded && graph->prepare(48000, 127).isEmpty() && restored->prepare(48000, 127).isEmpty();
            check("Native session save/reload prepares exact current graph with zero added PDC", prepared && graph->pdcLatency == 0 && restored->pdcLatency == 0);
            if (prepared)
            {
                const auto a = runGraph(*graph, pcm), b = runGraph(*restored, pcm), expected = reference(pcm, golden, 48000);
                check("Saved native graph retains actual filtered transfer", sameBits(a, b) && difference(a, expected) <= 1e-6);
                graph->stop(); restored->stop(); const auto after = restored->session(&error);
                check("Graph stop/reload retains exact BLM1 rather than histories", error.isEmpty()
                    && after["lanes"][0]["slots"][0]["state"].toString() == document["lanes"][0]["slots"][0]["state"].toString());
            }
        }
    }
    auto* result = new juce::DynamicObject(); result->setProperty("count", cases.size()); result->setProperty("failed", failed);
    result->setProperty("cases", juce::var(cases)); result->setProperty("maximumPcmError", maximumPcmError);
    result->setProperty("maximumResponseErrorDb", maximumResponseError);
    result->setProperty("claimLimit", "Synthetic offline Butterworth SOS/independent analogue-BLT DF1, target magnitude, edits, state and graph checks only. "
        "Zero buffering/PDC does not mean zero phase/group delay. Fixed-bank edits reset new histories; no dynamic transparency, peak, listening benefit, "
        "DAC, system-route, arbitrary plugin, allocation interception or realtime deadline qualification.");
    return juce::var(result);
}
} // namespace aura
