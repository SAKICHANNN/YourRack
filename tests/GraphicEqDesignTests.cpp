#include "audio/GraphicEqDesign.h"
#include "audio/GraphicEqText.h"
#include "audio/SampleRates.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <limits>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <numbers>
#include <string>
#include <vector>

namespace aura
{
namespace
{
// Independent direct evaluation of the stored float coefficients. This does
// not call the design FFT or its bin-error diagnostic.
std::complex<double> responseAt(const std::vector<float>& impulse, double rate, double hz)
{
    const double angle = -2.0 * std::numbers::pi * hz / rate;
    const std::complex<double> step{std::cos(angle), std::sin(angle)};
    std::complex<double> rotation{1, 0}, sum{};
    for (const float tap : impulse) { sum += double(tap) * rotation; rotation *= step; }
    return sum;
}
double responseDb(const std::vector<float>& impulse, double rate, double hz)
{
    const double magnitude = std::abs(responseAt(impulse, rate, hz));
    return magnitude > 0 ? 20.0 * std::log10(magnitude) : -std::numeric_limits<double>::infinity();
}
double maxTail(const std::vector<float>& impulse)
{
    double largest = 0;
    for (std::size_t n = 1; n < impulse.size(); ++n) largest = std::max(largest, std::abs(double(impulse[n])));
    return largest;
}
bool writeFresh(const std::filesystem::path& path, const std::string& bytes)
{
    if (std::filesystem::exists(path)) return false;
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), std::streamsize(bytes.size())); stream.flush();
    const bool written = bool(stream); stream.close(); return written && !stream.fail();
}
bool writeKernel(const std::filesystem::path& path, const std::vector<float>& impulse)
{
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
    std::string bytes; bytes.reserve(impulse.size() * 4);
    for (const auto tap : impulse)
    {
        const auto bits = std::bit_cast<std::uint32_t>(tap);
        for (unsigned byte = 0; byte < 4; ++byte) bytes.push_back(char(static_cast<unsigned char>(bits >> (byte * 8))));
    }
    return writeFresh(path, bytes);
}
}
int runGraphicEqDesignTests(const std::filesystem::path& evidence, const std::filesystem::path& hd650File)
{
    struct Measurement { std::uint32_t rate; std::size_t taps; double error, hz, gridError; bool passed; };
    std::vector<Measurement> responses;
    int failed = 0, count = 0;
    double sharpCriticalError = -1, sharpGridError = -1;
    std::string sharpRefusal;
    std::ostringstream hd650Report; hd650Report << std::setprecision(17) << '[';
    std::cout << std::setprecision(17) << "{\"cases\":[";
    const auto check = [&](const char* name, bool passed)
    {
        if (count++) std::cout << ",";
        std::cout << "\n{\"name\":" << std::quoted(name) << ",\"passed\":" << (passed ? "true" : "false") << "}";
        if (!passed) ++failed;
    };
    try
    {
        std::string error;
        {
            const GraphicEqCurve authored{{{20.00000000000001, -0.12345678901234567},
                {1000.1234567890123, -99.12345678901234}, {20000, 24}}, -7.123456789012345};
            std::string text; GraphicEqCurve decoded;
            check("authored curve text roundtrips exact double coordinates and preamp", GraphicEqText::format(authored, text, error)
                && GraphicEqText::parse(text, decoded, error) && decoded == authored);
            auto boundary = authored; boundary.points.clear();
            for (size_t i = 0; i < GraphicEqDesign::maxPoints; ++i)
                boundary.points.push_back({i + 1 == GraphicEqDesign::maxPoints ? 20000. : 20 * std::pow(1000., double(i) / 1023),
                    -double(i) / 1023});
            check("maximum authored point count formats within text limit without rounding", GraphicEqText::format(boundary, text, error)
                && text.size() <= GraphicEqText::maxTextBytes && GraphicEqText::parse(text, decoded, error) && decoded == boundary);
            const auto previous = text; boundary.points[1] = boundary.points[0];
            check("invalid authored curve retains prior formatted text", !GraphicEqText::format(boundary, text, error)
                && !error.empty() && text == previous);
        }
        const GraphicEqCurve midpoint{{{100, -12}, {10000, 0}}, -2.5};
        check("dB interpolates at geometric frequency midpoint", GraphicEqDesign::validate(midpoint, error)
            && std::abs(GraphicEqDesign::targetDb(midpoint, 1000) + 8.5) < 1e-12);
        check("endpoint gains hold at DC and above the final point", GraphicEqDesign::targetDb(midpoint, 0) == -14.5
            && GraphicEqDesign::targetDb(midpoint, 20) == -14.5 && GraphicEqDesign::targetDb(midpoint, 24000) == -2.5);
        check("negative and nonfinite response frequencies refuse evaluation", std::isnan(GraphicEqDesign::targetDb(midpoint, -1))
            && std::isnan(GraphicEqDesign::targetDb(midpoint, std::numeric_limits<double>::quiet_NaN())));
        const GraphicEqCurve onePoint{{{1234.125, -6.123456}}, 0};
        check("one decimal-frequency point is a constant gain without native EQ grid rounding",
            GraphicEqDesign::validate(onePoint, error) && GraphicEqDesign::targetDb(onePoint, 20) == -6.123456
                && GraphicEqDesign::targetDb(onePoint, 20000) == -6.123456);

        const std::string original = "\xef\xbb\xbf# retained source\r\nPreamp: -2.125 dB\r\nGraphicEQ: 20000 -3; 20.25 -7.125; 1000.5 +0.125; # comment\r\n";
        GraphicEqCurve parsed;
        check("UTF8 BOM CRLF comments sorting and optional preamp parse without changing source bytes",
            GraphicEqText::parse(original, parsed, error) && parsed.preampDb == -2.125 && parsed.points.size() == 3
                && parsed.points[0] == GraphicEqPoint{20.25, -7.125} && parsed.points[1] == GraphicEqPoint{1000.5, .125}
                && original.starts_with("\xef\xbb\xbf# retained source"));
        GraphicEqCurve noPreamp;
        check("common standalone AutoEq GraphicEQ needs no extra Preamp", GraphicEqText::parse("GraphicEQ: 20 -8; 1000 0; 20000 -4", noPreamp, error)
            && noPreamp.preampDb == 0 && noPreamp.points.size() == 3);
        const auto preserved = parsed;
        std::vector<std::string> rejected{
            "", "Preamp: -6 dB", "GraphicEQ:", "GraphicEQ: 20 0; 20 1", "GraphicEQ: 19.999 0",
            "GraphicEQ: 20000.01 0", "GraphicEQ: 20 nan", "GraphicEQ: inf 0", "GraphicEQ: 20 -100.01",
            "GraphicEQ: 20 24.01", "GraphicEQ: 20 0;; 100 0", "GraphicEQ: 20 0 garbage",
            "GraphicEQ: 20 0\nGraphicEQ: 1000 0", "GraphicEQ: 20 0\nPreamp: 0.01 dB",
            "GraphicEQ: 20 0\nPreamp: -24.01 dB", "GraphicEQ: 20 0\nPreamp: -1 dB\nPreamp: -2 dB",
            "Channel: L\nGraphicEQ: 20 0", "GraphicEQ: 20 0\nFilter 1: ON PK Fc 1000 Hz Gain 0 dB Q 1",
            "GraphicEQ: 20 0\nInclude: other.txt", "GraphicEQ: 20 0\nUnknown: 1",
            std::string("GraphicEQ: 20 0\0junk", 20), std::string("#\xc0\x80\nGraphicEQ: 20 0")
        };
        bool refused = true;
        for (const auto& text : rejected)
            refused &= !GraphicEqText::parse(text, parsed, error) && !error.empty() && parsed == preserved;
        check("unsupported scripts malformed numbers bad UTF8 and NUL reject the entire file and preserve the prior curve", refused);
        std::string bounded = "GraphicEQ: 20 0\n#";
        bounded.resize(GraphicEqText::maxTextBytes, 'x');
        GraphicEqCurve boundary;
        const bool exactLimit = GraphicEqText::parse(bounded, boundary, error);
        bounded += 'x';
        check("65536 byte source is supported and 65537 bytes refuses without publication", exactLimit
            && !GraphicEqText::parse(bounded, boundary, error) && boundary == GraphicEqCurve{{{20, 0}}, 0});
        std::string many = "GraphicEQ: ";
        for (int i = 0; i < 1024; ++i) many += (i ? "; " : "") + std::to_string(20 + i) + " -1";
        const bool maximumPoints = GraphicEqText::parse(many, boundary, error) && boundary.points.size() == 1024;
        many += "; 1044 -1";
        check("1024 points are supported and 1025 refuses", maximumPoints && !GraphicEqText::parse(many, boundary, error)
            && boundary.points.size() == 1024);
        auto invalid = midpoint; std::swap(invalid.points[0], invalid.points[1]);
        check("portable design requires strict order while only text import sorts", !GraphicEqDesign::validate(invalid, error));
        invalid = midpoint; invalid.points[0].gainDb = std::numeric_limits<double>::infinity();
        check("portable design rejects nonfinite curve coefficients", !GraphicEqDesign::validate(invalid, error));

        // Predefined contract: this broad AutoEq-like curve has >3 octaves
        // between knots. All eight rates must meet 0.10 dB, unchanged after runs.
        const GraphicEqCurve smooth{{{20, -8}, {200, -3}, {2000, 0}, {20000, -5}}, -1.25};
        const GraphicEqCurve flat{{{20, 0}, {20000, 0}}, 0};
        if (!evidence.empty())
        {
            std::filesystem::create_directories(evidence);
            std::ostringstream csv, json;
            csv << std::setprecision(17) << "frequencyHz,gainDb\n";
            json << std::setprecision(17) << "{\"preampDb\":" << smooth.preampDb << ",\"points\":[";
            for (std::size_t i = 0; i < smooth.points.size(); ++i)
            {
                const auto& point = smooth.points[i]; csv << point.frequencyHz << ',' << point.gainDb << '\n';
                if (i) json << ',';
                json << "{\"frequencyHz\":" << point.frequencyHz << ",\"gainDb\":" << point.gainDb << '}';
            }
            json << "],\"kernelFormat\":\"float32-little-endian-mono\",\"preampAlreadyInKernel\":true,\"smoothToleranceDb\":0.10}\n";
            check("fresh evidence records exact representative nodes and file preamp without overwriting history",
                writeFresh(evidence / "curve.csv", csv.str()) && writeFresh(evidence / "curve.json", json.str()));
        }
        constexpr std::array<std::size_t, 8> lengths{16384, 16384, 32768, 32768, 65536, 65536, 131072, 131072};
        bool allRates = true, flatRates = true, causal = true;
        for (std::size_t index = 0; index < internalProcessingSampleRates.size(); ++index)
        {
            const auto rate = internalProcessingSampleRates[index];
            GraphicEqDesign::Result designed, neutral;
            const bool built = GraphicEqDesign::design(smooth, rate, designed, error);
            double largest = 0, worstHz = 0; bool finiteResponse = built;
            if (built)
            {
                for (int sample = 0; sample <= 40; ++sample)
                {
                    const double hz = 20.0 * std::pow(1000.0, double(sample) / 40.0);
                    const auto difference = std::abs(responseDb(designed.impulse, rate, hz) - GraphicEqDesign::targetDb(smooth, hz));
                    finiteResponse &= std::isfinite(difference);
                    if (difference > largest) { largest = difference; worstHz = hz; }
                }
                for (const auto& point : smooth.points)
                {
                    const auto difference = std::abs(responseDb(designed.impulse, rate, point.frequencyHz)
                        - GraphicEqDesign::targetDb(smooth, point.frequencyHz));
                    finiteResponse &= std::isfinite(difference); largest = std::max(largest, difference);
                }
                const auto peak = std::max_element(designed.impulse.begin(), designed.impulse.end(),
                    [](float a, float b) { return std::abs(a) < std::abs(b); });
                causal &= std::size_t(peak - designed.impulse.begin()) < 256;
            }
            else { largest = std::numeric_limits<double>::infinity(); causal = false; }
            const bool quality = built && finiteResponse && designed.sampleRate == rate && designed.impulse.size() == lengths[index]
                && largest <= .10 && designed.maximumGridErrorDb <= .10;
            allRates &= quality;
            const bool neutralBuilt = GraphicEqDesign::design(flat, rate, neutral, error);
            flatRates &= neutralBuilt && neutral.impulse.size() == lengths[index]
                && std::abs(double(neutral.impulse[0]) - 1.0) <= 2e-7 && maxTail(neutral.impulse) <= 2e-7;
            responses.push_back({rate, designed.impulse.size(), std::isfinite(largest) ? largest : -1.0,
                                 worstHz, designed.maximumGridErrorDb, quality});
            if (!evidence.empty())
                check("actual stored float FIR exports as fresh little endian evidence", built
                    && writeKernel(evidence / ("graphic-eq-" + std::to_string(rate) + ".f32le"), designed.impulse));
        }
        check("broad correction actual float FIR meets fixed 0.10 dB target contract at all eight internal rates", allRates);
        check("flat correction is an impulse without SRC lowpass at all eight internal rates", flatRates);
        check("minimum phase derived correction has no half-length linear-phase delay", causal);
        {
            using PhaseMode = GraphicEqDesign::PhaseMode;
            bool symmetric = true, response = true, delayedIdentity = true, groupDelay = true;
            for (std::size_t index = 0; index < internalProcessingSampleRates.size(); ++index)
            {
                const auto rate = internalProcessingSampleRates[index];
                GraphicEqDesign::Result linear, neutral;
                const bool built = GraphicEqDesign::design(smooth, rate, linear, error, PhaseMode::linearPhase);
                const bool identityBuilt = GraphicEqDesign::design(flat, rate, neutral, error, PhaseMode::linearPhase);
                symmetric &= built && linear.phaseMode == PhaseMode::linearPhase && linear.tapCount % 2 == 1
                    && linear.tapCount <= GraphicEqDesign::maxTaps && linear.impulse.size() == linear.tapCount
                    && linear.groupDelaySamples == (linear.tapCount - 1) / 2
                    && std::equal(linear.impulse.begin(), linear.impulse.end(), linear.impulse.rbegin());
                response &= built && linear.qualityAccepted && linear.maximumGridErrorDb <= .10
                    && linear.maximumCriticalErrorDb <= .10 && linear.maximumErrorDb <= .10;
                if (built)
                {
                    for (int sample = 0; sample <= 40; ++sample)
                    {
                        const double hz = 20.0 * std::pow(1000.0, double(sample) / 40.0);
                        response &= std::abs(responseDb(linear.impulse, rate, hz) - GraphicEqDesign::targetDb(smooth, hz)) <= .10;
                    }
                    for (std::size_t p = 0; p < smooth.points.size(); ++p)
                    {
                        const auto& point = smooth.points[p];
                        response &= std::abs(responseDb(linear.impulse, rate, point.frequencyHz) - point.gainDb - smooth.preampDb) <= .10;
                        if (p + 1 < smooth.points.size())
                            response &= std::abs(responseDb(linear.impulse, rate, std::sqrt(point.frequencyHz * smooth.points[p + 1].frequencyHz))
                                - .5 * (point.gainDb + smooth.points[p + 1].gainDb) - smooth.preampDb) <= .10;
                    }
                    // Independent phase slope at two off-grid frequencies.
                    // Small separation avoids phase-wrap ambiguity even at the cap.
                    constexpr double hz = 997.123;
                    const double separation = double(rate) / (8.0 * double(linear.tapCount));
                    const auto a = responseAt(linear.impulse, rate, hz);
                    const auto b = responseAt(linear.impulse, rate, hz + separation);
                    const double measuredDelay = -std::arg(b * std::conj(a)) * double(rate)
                        / (2 * std::numbers::pi * separation);
                    groupDelay &= std::isfinite(measuredDelay)
                        && std::abs(measuredDelay - double(linear.groupDelaySamples)) < 1e-4;
                }
                else groupDelay = false;
                delayedIdentity &= identityBuilt && neutral.tapCount == lengths[index] - 1
                    && neutral.groupDelaySamples == (lengths[index] - 2) / 2;
                if (identityBuilt) for (std::size_t n = 0; n < neutral.impulse.size(); ++n)
                    delayedIdentity &= std::abs(double(neutral.impulse[n]) - (n == neutral.groupDelaySamples ? 1.0 : 0.0)) <= 2e-7;
            }
            check("linear phase correction is an exactly symmetric bounded odd float FIR at all eight internal rates", symmetric);
            check("linear phase preserves requested magnitude and fixed grid/critical admission bounds at all eight rates", response);
            check("linear phase direct off-grid phase slope equals the reported integer group delay at all eight rates", groupDelay);
            check("linear phase flat correction is a delayed identity without an SRC lowpass at all eight rates", delayedIdentity);
            GraphicEqDesign::Result linearGain;
            const GraphicEqCurve constantLinear{{{20, -9.25}, {20000, -9.25}}, -3.125};
            bool once = GraphicEqDesign::design(constantLinear, 48000, linearGain, error, PhaseMode::linearPhase);
            if (once) for (std::size_t n = 0; n < linearGain.impulse.size(); ++n)
                once &= std::abs(double(linearGain.impulse[n])
                    - (n == linearGain.groupDelaySamples ? std::pow(10.0, -12.375 / 20.0) : 0.0)) <= 2e-7;
            check("linear phase file preamp scales the delayed kernel exactly once", once);
            check("invalid phase refuses design and clears previously playable coefficients",
                !GraphicEqDesign::design(smooth, 48000, linearGain, error, static_cast<PhaseMode>(3))
                    && !error.empty() && linearGain.impulse.empty() && !linearGain.sampleRate);
            check("linear phase unsupported rate refuses without a playable kernel",
                !GraphicEqDesign::design(smooth, 32000, linearGain, error, PhaseMode::linearPhase)
                    && !error.empty() && linearGain.impulse.empty() && !linearGain.sampleRate);
            const GraphicEqCurve sharpLinear{{{20, 0}, {999, 0}, {1000, -60}, {1001, 0}, {20000, 0}}, 0};
            check("linear phase unrepresentable notch refuses at the same fixed fidelity bound and tap cap",
                !GraphicEqDesign::design(sharpLinear, 48000, linearGain, error, PhaseMode::linearPhase)
                    && linearGain.impulse.empty() && !linearGain.qualityAccepted
                    && linearGain.tapCount == GraphicEqDesign::maxTaps - 1 && linearGain.maximumErrorDb > .10 && !error.empty());
        }
        GraphicEqDesign::Result gain;
        const GraphicEqCurve constant{{{20, -9.25}, {20000, -9.25}}, -3.125};
        check("file preamp scales once without peak DC or unity normalization", GraphicEqDesign::design(constant, 48000, gain, error)
            && std::abs(double(gain.impulse[0]) - std::pow(10.0, -12.375 / 20.0)) <= 2e-7 && maxTail(gain.impulse) <= 2e-7);
        const GraphicEqCurve boost{{{20, 6}, {20000, 6}}, 0};
        check("positive correction gain is retained rather than silently attenuated", GraphicEqDesign::design(boost, 48000, gain, error)
            && gain.impulse[0] > 1.99f && gain.maximumGridGainDb > 5.99);
        check("unsupported sample rate clears derived output instead of retaining an old kernel",
            !GraphicEqDesign::design(smooth, 32000, gain, error) && !error.empty() && gain.impulse.empty() && !gain.sampleRate
                && GraphicEqDesign::tapCount(32000) == 0);
        const GraphicEqCurve sharp{{{20, 0}, {999, 0}, {1000, -60}, {1001, 0}, {20000, 0}}, 0};
        const bool sharpBuilt = GraphicEqDesign::design(sharp, 48000, gain, error);
        sharpCriticalError = gain.maximumCriticalErrorDb;
        sharpGridError = gain.maximumGridErrorDb;
        sharpRefusal = error;
        check("unrepresentable sharp notch refuses playback coefficients at the fixed tolerance and cap", !sharpBuilt
            && gain.impulse.empty() && !gain.qualityAccepted && gain.tapCount == GraphicEqDesign::maxTaps
            && gain.maximumErrorDb > GraphicEqDesign::maximumErrorDb && !error.empty() && sharp.points[2].gainDb == -60);
        using PhaseMode = GraphicEqDesign::PhaseMode;
        {
            // This bass corner's original 4095-tap Hann response misses
            // the limit. The alternate must pass without changing the curve.
            const GraphicEqCurve bassCorner{{{20,0}, {30,0}, {85,-2}, {180,-2}, {20000,-2}}, 0};
            GraphicEqDesign::Result standard, shorter, fixed;
            const bool admitted = GraphicEqDesign::design(bassCorner, 48000, standard, error, PhaseMode::linearPhase)
                && GraphicEqDesign::design(bassCorner, 48000, shorter, error, PhaseMode::shortLinearPhase);
            check("short linear fallback qualifies a bass corner at its 4095-tap budget", admitted
                && shorter.tapCount == 4095 && shorter.groupDelaySamples == 2047
                && shorter.maximumErrorDb <= .10
                && std::equal(shorter.impulse.begin(), shorter.impulse.end(), shorter.impulse.rbegin()));
            check("short bass corner reproduces the same fixed kernel on reopen", admitted
                && GraphicEqDesign::designFixed(bassCorner, 48000, shorter.tapCount, fixed, error, PhaseMode::shortLinearPhase)
                && fixed.impulse == shorter.impulse);
            check("a legacy short kernel remains byte identical when its admitted length is frozen", admitted
                && GraphicEqDesign::designFixed(bassCorner, 48000, standard.tapCount, fixed, error, PhaseMode::shortLinearPhase)
                && fixed.impulse == standard.impulse);
        }
        const GraphicEqCurve broadCut{{{20,0}, {250,0}, {1000,-3}, {4000,0}, {20000,0}},0};
        for (const auto rate : {44100u, 48000u, 192000u, 384000u})
        {
            GraphicEqDesign::Result standard, shorter;
            check("short linear design delivers shorter symmetric FIR within the original response tolerance",
                GraphicEqDesign::design(broadCut, rate, standard, error, PhaseMode::linearPhase)
                && GraphicEqDesign::design(broadCut, rate, shorter, error, PhaseMode::shortLinearPhase)
                && shorter.groupDelaySamples < standard.groupDelaySamples && shorter.maximumErrorDb <= .10
                && shorter.groupDelaySamples == (shorter.tapCount - 1) / 2
                && std::equal(shorter.impulse.begin(), shorter.impulse.end(), shorter.impulse.rbegin()));
        }
        for (const auto phase : {PhaseMode::minimumPhase, PhaseMode::linearPhase, PhaseMode::shortLinearPhase})
        {
            GraphicEqDesign::Result adaptive, fixed;
            const bool original = GraphicEqDesign::design(smooth, 48000, adaptive, error, phase);
            check("fixed-length live design reproduces admitted adaptive FIR exactly", original
                && GraphicEqDesign::designFixed(smooth, 48000, adaptive.tapCount, fixed, error, phase)
                && fixed.impulse == adaptive.impulse && fixed.groupDelaySamples == adaptive.groupDelaySamples
                && fixed.maximumErrorDb == adaptive.maximumErrorDb && fixed.attempts == 1);
            const auto initial = GraphicEqDesign::tapCount(48000, phase) - (GraphicEqDesign::isLinearPhase(phase) ? 1 : 0);
            check("fixed-length fidelity refusal cannot grow the live geometry", !GraphicEqDesign::designFixed(sharp, 48000,
                initial, fixed, error, phase) && fixed.impulse.empty() && !fixed.qualityAccepted
                && fixed.tapCount == initial && fixed.attempts == 1 && fixed.maximumErrorDb > .10 && !error.empty());
            std::atomic<bool> cancel{true};
            check("cancelled live design has no playable or stale result", !GraphicEqDesign::designFixed(smooth, 48000,
                initial, fixed, error, phase, &cancel) && fixed.impulse.empty() && !fixed.sampleRate && error.find("cancelled") != std::string::npos);
            bool refused = true;
            for (const auto invalid : {std::size_t(0),std::size_t(1),std::size_t(12345),GraphicEqDesign::maxTaps+1})
                refused &= !GraphicEqDesign::designFixed(smooth, 48000, invalid, fixed, error, phase)
                    && fixed.impulse.empty() && !error.empty();
            check("unsupported live geometry refuses without an alternative length", refused);
        }
        if (!hd650File.empty())
        {
            std::ifstream sourceFile(hd650File, std::ios::binary);
            const std::string hdSource{std::istreambuf_iterator<char>(sourceFile), std::istreambuf_iterator<char>()};
            GraphicEqCurve hdCurve;
            const bool fixtureParsed = bool(sourceFile) && GraphicEqText::parse(hdSource, hdCurve, error);
            const bool fixture = fixtureParsed && hdCurve.points.size() == 127 && hdCurve.preampDb == 0
                && hdCurve.points.front() == GraphicEqPoint{20, -.5} && hdCurve.points.back() == GraphicEqPoint{19871, -6.5};
            check("supplied retained HD650 fixture has the expected bounded curve geometry", fixture);
            if (fixture)
            {
                if (!evidence.empty())
                {
                    std::ostringstream json, csv;
                    json << std::setprecision(17) << "{\"preampDb\":0,\"points\":[";
                    csv << std::setprecision(17) << "frequencyHz,gainDb\n";
                    for (std::size_t i = 0; i < hdCurve.points.size(); ++i)
                    {
                        const auto& point = hdCurve.points[i];
                        if (i) json << ',';
                        json << "{\"frequencyHz\":" << point.frequencyHz << ",\"gainDb\":" << point.gainDb << '}';
                        csv << point.frequencyHz << ',' << point.gainDb << '\n';
                    }
                    json << "],\"kernelFormat\":\"float32-little-endian-mono\",\"preampAlreadyInKernel\":true,\"toleranceDb\":0.10}\n";
                    check("fresh HD650 evidence retains source nodes and preamp without overwrite", writeFresh(evidence / "hd650-source.txt", hdSource)
                        && writeFresh(evidence / "hd650-curve.json", json.str()) && writeFresh(evidence / "hd650-curve.csv", csv.str()));
                }
                for (std::size_t i = 0; i < internalProcessingSampleRates.size(); ++i)
                {
                    const auto rate = internalProcessingSampleRates[i]; GraphicEqDesign::Result hd;
                    const bool accepted = GraphicEqDesign::design(hdCurve, rate, hd, error);
                    double independentError = 0; bool finite = true;
                    if (accepted)
                    {
                        for (std::size_t p = 0; p < hdCurve.points.size(); ++p)
                        {
                            const auto& point = hdCurve.points[p];
                            const double difference = std::abs(responseDb(hd.impulse, rate, point.frequencyHz) - point.gainDb - hdCurve.preampDb);
                            finite &= std::isfinite(difference); independentError = std::max(independentError, difference);
                            if (p + 1 < hdCurve.points.size())
                            {
                                const auto& next = hdCurve.points[p + 1];
                                const double midDifference = std::abs(responseDb(hd.impulse, rate, std::sqrt(point.frequencyHz * next.frequencyHz))
                                    - .5 * (point.gainDb + next.gainDb) - hdCurve.preampDb);
                                finite &= std::isfinite(midDifference); independentError = std::max(independentError, midDifference);
                            }
                        }
                    }
                    const bool expected = i < 6;
                    check("HD650 rate admits only independently verified kernels and refuses over-cap fidelity errors", expected
                        ? accepted && hd.qualityAccepted && finite && independentError <= .10 && hd.maximumErrorDb <= .10
                            && hd.tapCount == lengths[i] * 2 && hd.attempts == 2
                        : !accepted && !hd.qualityAccepted && hd.impulse.empty() && hd.tapCount == GraphicEqDesign::maxTaps
                            && hd.maximumErrorDb > .10 && !error.empty());
                    if (i) hd650Report << ',';
                    hd650Report << "{\"sampleRate\":" << rate << ",\"accepted\":" << (accepted ? "true" : "false")
                        << ",\"taps\":" << hd.tapCount << ",\"attempts\":" << hd.attempts << ",\"gridErrorDb\":" << hd.maximumGridErrorDb
                        << ",\"criticalErrorDb\":" << hd.maximumCriticalErrorDb << ",\"combinedErrorDb\":" << hd.maximumErrorDb
                        << ",\"worstHz\":" << hd.worstErrorHz << ",\"independentCriticalErrorDb\":" << (accepted ? independentError : -1)
                        << ",\"error\":" << std::quoted(error) << '}';
                    if (!evidence.empty())
                    {
                        if (accepted) check("fresh HD650 admitted float kernel evidence exports without overwriting history",
                            writeKernel(evidence / ("hd650-graphic-eq-" + std::to_string(rate) + ".f32le"), hd.impulse));
                        else
                        {
                            std::ostringstream refusal;
                            refusal << std::setprecision(17) << "{\"sampleRate\":" << rate << ",\"tapCount\":" << hd.tapCount
                                << ",\"maximumErrorDb\":" << hd.maximumErrorDb << ",\"worstErrorHz\":" << hd.worstErrorHz
                                << ",\"error\":" << std::quoted(error) << ",\"playableKernelRetained\":false}\n";
                            check("fresh HD650 rejected-rate evidence records refusal and retains no playable FIR",
                                writeFresh(evidence / ("hd650-" + std::to_string(rate) + ".rejected.json"), refusal.str()));
                        }
                    }
                }
            }
        }
    }
    catch (...)
    { check("qualification completed without an unhandled allocation or processor exception", false); }
    std::cout << "\n],\"checks\":" << count << ",\"failed\":" << failed
        << ",\"smoothCurveToleranceDb\":0.10,\"smoothCurveResponses\":[";
    for (std::size_t i = 0; i < responses.size(); ++i)
    {
        const auto& response = responses[i];
        if (i) std::cout << ",";
        std::cout << "{\"sampleRate\":" << response.rate << ",\"tapCount\":" << response.taps
            << ",\"directDftMaxErrorDb\":" << response.error << ",\"worstDirectDftHz\":" << response.hz
            << ",\"fftGridMaxErrorDb\":" << response.gridError << ",\"passed010dB\":" << (response.passed ? "true" : "false") << "}";
    }
    hd650Report << ']';
    std::cout << "],\"sharpNotchCriticalErrorDb\":" << sharpCriticalError << ",\"sharpNotchGridErrorDb\":" << sharpGridError
        << ",\"sharpRefusal\":" << std::quoted(sharpRefusal) << ",\"hd650FixtureSupplied\":" << (!hd650File.empty() ? "true" : "false")
        << ",\"hd650Responses\":" << hd650Report.str()
        << ",\"claim\":\"Strict GraphicEQ curve correction; not byte-identical Equalizer APO or headphone calibration.\"}\n";
    return failed ? 1 : 0;
}
}
int main(int argc, char** argv)
{
    if (argc > 3 || (argc >= 2 && !*argv[1]) || (argc == 3 && !*argv[2]))
    { std::cerr << "Usage: AuraGraphicEqDesignTests [fresh-evidence-directory [retained-HD650-GraphicEQ-file]]\n"; return 2; }
    return aura::runGraphicEqDesignTests(argc >= 2 ? std::filesystem::path(argv[1]) : std::filesystem::path{},
        argc == 3 ? std::filesystem::path(argv[2]) : std::filesystem::path{});
}
