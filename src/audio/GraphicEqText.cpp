#include "GraphicEqText.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

namespace aura
{
bool GraphicEqText::format(const GraphicEqCurve& curve, std::string& output, std::string& error)
{
    if (!GraphicEqDesign::validate(curve, error)) return false;
    try
    {
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << std::setprecision(std::numeric_limits<double>::max_digits10)
             << "# AURA edited curve\nPreamp: " << curve.preampDb << " dB\nGraphicEQ: ";
        for (std::size_t i = 0; i < curve.points.size(); ++i)
        {
            if (i) text << "; ";
            text << curve.points[i].frequencyHz << ' ' << curve.points[i].gainDb;
        }
        text << '\n';
        auto candidate = text.str();
        if (candidate.size() > maxTextBytes) { error = "Edited curve text exceeds 64 KiB."; return false; }
        output = std::move(candidate); error.clear(); return true;
    }
    catch (...) { error = "Cannot format the edited curve."; return false; }
}
namespace
{
bool utf8(std::string_view text) noexcept
{
    for (std::size_t i = 0; i < text.size();)
    {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte < 0x80)
        {
            if (!byte || (byte < 32 && byte != '\t' && byte != '\r' && byte != '\n') || byte == 127) return false;
            ++i; continue;
        }
        unsigned count = 0; std::uint32_t code = 0, minimum = 0;
        if ((byte & 0xe0) == 0xc0) { count = 2; code = byte & 0x1f; minimum = 0x80; }
        else if ((byte & 0xf0) == 0xe0) { count = 3; code = byte & 0x0f; minimum = 0x800; }
        else if ((byte & 0xf8) == 0xf0) { count = 4; code = byte & 7; minimum = 0x10000; }
        else return false;
        if (text.size() - i < count) return false;
        for (unsigned offset = 1; offset < count; ++offset)
        {
            const auto next = static_cast<unsigned char>(text[i + offset]);
            if ((next & 0xc0) != 0x80) return false;
            code = (code << 6) | (next & 0x3f);
        }
        if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)) return false;
        i += count;
    }
    return true;
}
bool space(char c) noexcept { return c == ' ' || c == '\t'; }
std::string_view trim(std::string_view text) noexcept
{
    while (!text.empty() && space(text.front())) text.remove_prefix(1);
    while (!text.empty() && space(text.back())) text.remove_suffix(1);
    return text;
}
bool number(std::string_view text, double& value) noexcept
{
    if (text.empty() || text.size() > 128) return false;
    if (text.front() == '+')
    {
        text.remove_prefix(1);
        if (text.empty() || text.front() == '+' || text.front() == '-') return false;
    }
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value, std::chars_format::general);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && std::isfinite(value);
}
bool pair(std::string_view text, double& first, double& second) noexcept
{
    text = trim(text); const auto split = text.find_first_of(" \t");
    return split != std::string_view::npos && number(text.substr(0, split), first)
        && number(trim(text.substr(split)), second);
}
}
std::optional<GraphicEqDesign::PhaseMode> GraphicEqText::exportedPhase(std::string_view source)
{
    using Phase = GraphicEqDesign::PhaseMode;
    if (source.size() > maxTextBytes) return {};
    const auto original = source;
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    const auto takeLine = [&]
    {
        const auto end = source.find('\n');
        auto line = source.substr(0, end);
        source = end == std::string_view::npos ? std::string_view{} : source.substr(end + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        return line;
    };
    if (takeLine() != exportHeading || !takeLine().starts_with("# State: ")) return {};
    auto line = takeLine();
    if (line.size() < exportPhasePrefix.size() + exportPhaseSuffix.size()
        || !line.starts_with(exportPhasePrefix) || !line.ends_with(exportPhaseSuffix)) return {};
    line.remove_prefix(exportPhasePrefix.size());
    line.remove_suffix(exportPhaseSuffix.size());
    for (const auto phase : {Phase::minimumPhase, Phase::linearPhase, Phase::shortLinearPhase})
        if (line == GraphicEqDesign::phaseKey(phase))
        {
            GraphicEqCurve curve; std::string error;
            return parse(original, curve, error) ? std::optional{phase} : std::nullopt;
        }
    return {};
}
bool GraphicEqText::parse(std::string_view source, GraphicEqCurve& output, std::string& error)
{
    error.clear(); std::size_t lineNumber = 0;
    const auto fail = [&](const char* message)
    {
        error = (lineNumber ? "Line " + std::to_string(lineNumber) + ": " : std::string{}) + message;
        return false;
    };
    if (source.empty() || source.size() > maxTextBytes || !utf8(source))
        return fail("GraphicEQ text requires 1..65536 UTF-8 bytes without NUL or control characters.");
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    try
    {
        GraphicEqCurve candidate; bool graphic = false, preamp = false;
        while (!source.empty())
        {
            ++lineNumber; const auto end = source.find('\n'); auto line = source.substr(0, end);
            source = end == std::string_view::npos ? std::string_view{} : source.substr(end + 1);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            line = trim(line.substr(0, line.find('#')));
            if (line.empty()) continue;
            const auto colon = line.find(':');
            if (colon == std::string_view::npos) return fail("Expected one GraphicEQ command and optional Preamp command.");
            const auto command = trim(line.substr(0, colon)); auto body = trim(line.substr(colon + 1));
            if (command == "Preamp")
            {
                if (preamp || body.size() < 2 || body.substr(body.size() - 2) != "dB")
                    return fail("Require at most one Preamp: value dB command.");
                body = trim(body.substr(0, body.size() - 2));
                if (!number(body, candidate.preampDb) || candidate.preampDb < -24 || candidate.preampDb > 0)
                    return fail("Preamp must be finite and within -24..0 dB.");
                preamp = true; continue;
            }
            if (command != "GraphicEQ" || graphic)
                return fail("Only one GraphicEQ and optional Preamp are supported; other commands and mixed scripts are rejected.");
            graphic = true;
            if (body.empty()) return fail("GraphicEQ requires frequency/gain pairs.");
            while (!body.empty())
            {
                const auto separator = body.find(';'); const auto entry = body.substr(0, separator);
                GraphicEqPoint point;
                if (candidate.points.size() >= GraphicEqDesign::maxPoints || !pair(entry, point.frequencyHz, point.gainDb))
                    return fail("GraphicEQ requires at most 1024 finite frequency/gain pairs separated by semicolons.");
                candidate.points.push_back(point);
                if (separator == std::string_view::npos) break;
                body = trim(body.substr(separator + 1)); // One trailing semicolon is allowed.
            }
        }
        if (!graphic) return fail("Require one GraphicEQ command; Preamp alone is not a correction curve.");
        std::sort(candidate.points.begin(), candidate.points.end(),
            [](const auto& a, const auto& b) { return a.frequencyHz < b.frequencyHz; });
        if (!GraphicEqDesign::validate(candidate, error)) return false;
        output = std::move(candidate); return true;
    }
    catch (...) { return fail("GraphicEQ text allocation failed; no curve published."); }
}
}
