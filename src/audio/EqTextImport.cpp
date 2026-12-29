#include "EqTextImport.h"
#include "ParametricEqProcessor.h"
#include "QShelfProcessor.h"
#include "PluginLibrary.h"
#include "GraphicEqProcessor.h"
#include "GraphicEqText.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace aura
{
namespace
{
constexpr std::size_t maxTextBytes = 64 * 1024, maxRecords = 64;
constexpr const char* referenceUrl = "https://sourceforge.net/p/equalizerapo/wiki/Configuration%20reference/";
struct Filter
{
    EqBandType type = EqBandType::bell;
    double hz = 0, gain = 0, q = 1;
    std::size_t line = 0;
    bool enabled = false;
    unsigned channels = 3;
};
struct ChannelPreamps { std::array<int, 2> hundredths{}; };
bool fail(juce::String& error, std::size_t line, const char* detail)
{
    error = (line == 0 ? juce::String() : "Line " + juce::String(int(line)) + ": ") + detail;
    return false;
}
bool space(char value) noexcept { return value == ' ' || value == '\t'; }
std::string_view trim(std::string_view text) noexcept
{
    while (!text.empty() && space(text.front())) text.remove_prefix(1);
    while (!text.empty() && space(text.back())) text.remove_suffix(1);
    return text;
}
bool number(std::string_view token, double& output) noexcept
{
    if (token.empty() || token.size() > 128) return false;
    if (token.front() == '+')
    {
        token.remove_prefix(1);
        if (!token.empty() && (token.front() == '+' || token.front() == '-')) return false;
    }
    if (token.empty()) return false;
    const auto parsed = std::from_chars(token.data(), token.data() + token.size(), output,
                                        std::chars_format::general);
    return parsed.ec == std::errc() && parsed.ptr == token.data() + token.size() && std::isfinite(output);
}
bool onGrid(double value, double scale) noexcept
{
    const auto scaled = value * scale;
    const auto tolerance = 64 * std::numeric_limits<double>::epsilon() * std::max(1.0, std::abs(scaled));
    return std::abs(scaled - std::round(scaled)) <= tolerance;
}
bool hasChannelCommand(std::string_view source) noexcept
{
    if (source.size() > maxTextBytes) return false;
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    while (!source.empty())
    {
        const auto newline = source.find('\n');
        auto line = source.substr(0, newline);
        if (newline == std::string_view::npos) source = {};
        else source.remove_prefix(newline + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        line = trim(line.substr(0, line.find('#')));
        if (line.substr(0, line.find_first_of(" \t")) == "Channel:") return true;
    }
    return false;
}
bool hasGraphicCommand(std::string_view source) noexcept
{
    if (source.size() > maxTextBytes) return false;
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    while (!source.empty())
    {
        const auto newline = source.find('\n');
        auto line = source.substr(0, newline);
        source = newline == std::string_view::npos ? std::string_view{} : source.substr(newline + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        line = trim(line.substr(0, line.find('#')));
        if (trim(line.substr(0, line.find(':'))) == "GraphicEQ") return true;
    }
    return false;
}
juce::var graphicSession(std::string_view text, const juce::String& title, juce::String& error, GraphicEqDesign::PhaseMode phase)
{
    GraphicEqCurve curve; std::string problem;
    if (!GraphicEqText::parse(text, curve, problem)) { error = juce::String(problem); return {}; }
    ProcessGraph graph;
    // Preserve the standard new-session output protection. No added curve
    // normalization, MASTER change or inferred headphone calibration.
    const auto importedTitle = title.isEmpty() ? juce::String("Imported GraphicEQ") : title;
    auto slot = PluginLibrary::builtin("graphic-eq");
    auto* processor = slot ? dynamic_cast<GraphicEqProcessor*>(slot->processor.get()) : nullptr;
    if (!processor || !processor->setPhaseMode(phase, problem)
        || !processor->setCurve(curve, problem, text, importedTitle.toStdString()))
    { error = problem.empty() ? "Cannot configure the Curve EQ provider." : juce::String(problem); return {}; }
    graph.lanes[0]->name = "Curve correction";
    graph.lanes[0]->slots.push_back(std::move(slot));
    auto document = graph.session(&error);
    if (!document.isObject() || error.isNotEmpty()) return {};
    document.getDynamicObject()->setProperty("name", importedTitle);
    auto* metadata = new juce::DynamicObject;
    metadata->setProperty("version", 4); metadata->setProperty("kind", "graphic-eq");
    const bool linearPhase = GraphicEqDesign::isLinearPhase(phase);
    if (linearPhase) { metadata->setProperty("version", 5); metadata->setProperty("phaseMode", GraphicEqDesign::phaseKey(phase)); }
    metadata->setProperty("format", "Equalizer APO GraphicEQ text subset");
    metadata->setProperty("pointCount", int(curve.points.size())); metadata->setProperty("processorCount", 1);
    metadata->setProperty("preampDb", curve.preampDb); metadata->setProperty("title", importedTitle);
    metadata->setProperty("sourceText", juce::String::fromUTF8(text.data(), int(text.size())));
    metadata->setProperty("provenance", referenceUrl);
    metadata->setProperty("description", "One shared stereo GraphicEQ curve, optional Preamp. Log-frequency/dB target with endpoint hold; minimum-phase FIR rebuilt at actual internal processing rate, bounded adaptive 16k..128k taps. Preparation requires at most 0.10 dB sampled float-kernel error over FFT bins, authored nodes and log midpoints; not a continuous-frequency guarantee. Unsupported curve/rate combinations refuse preparation. No normalization or gain fitting. Finite filter/window and FFT lengths differ from Equalizer APO; not byte-equivalent, measured headphone calibration, or arbitrary PCM peak protection. Mixed Channel/parametric/GraphicEQ scripts are rejected.");
    if (linearPhase) metadata->setProperty("description", "Shared stereo GraphicEQ curve with optional Preamp; symmetric linear-phase FIR rebuilt at the actual internal rate. Short mode starts with a smaller FIR and grows if needed to meet the same sampled 0.10 dB limit. Latency includes group delay and convolution buffering. Pre-ringing is possible. Live curve editing retains prepared phase and latency.");
    document.getDynamicObject()->setProperty("eqTextImport", juce::var(metadata));
    return document;
}
bool parse(std::string_view source, std::vector<Filter>& filters, double& preamp, juce::String& error,
           ChannelPreamps* channelPreamps = nullptr)
{
    if (source.empty() || source.size() > maxTextBytes)
        return fail(error, 0, "EQ text must contain 1 to 65536 bytes.");
    if (source.find('\0') != std::string_view::npos
        || !juce::CharPointer_UTF8::isValidString(source.data(), int(source.size())))
        return fail(error, 0, "EQ text must be UTF-8 without NUL bytes.");
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    std::array<std::uint32_t, maxRecords> numbers{};
    std::size_t recordCount = 0, lineNumber = 0;
    bool hasPreamp = false;
    unsigned selectedChannels = 3;
    while (!source.empty())
    {
        ++lineNumber;
        const auto newline = source.find('\n');
        auto line = source.substr(0, newline);
        if (newline == std::string_view::npos) source = {};
        else source.remove_prefix(newline + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const auto comment = line.find('#');
        if (comment != std::string_view::npos) line = line.substr(0, comment);
        line = trim(line);
        if (line.empty()) continue;
        std::array<std::string_view, 13> tokens{};
        std::size_t count = 0;
        while (!line.empty())
        {
            if (count == tokens.size()) return fail(error, lineNumber, "Too many tokens or unsupported command.");
            const auto end = line.find_first_of(" \t");
            tokens[count++] = line.substr(0, end);
            if (end == std::string_view::npos) line = {};
            else line = trim(line.substr(end));
        }
        if (channelPreamps && tokens[0] == "Channel:")
        {
            if (count < 2) return fail(error, lineNumber, "Channel requires L/R, 1/2, a stereo space list, or ALL/all.");
            unsigned selected = 0;
            for (std::size_t i = 1; i < count; ++i)
            {
                if (tokens[i] == "ALL" || tokens[i] == "all")
                {
                    if (count != 2) return fail(error, lineNumber, "ALL/all must be the only Channel selection.");
                    selected = 3;
                }
                else if (tokens[i] == "L" || tokens[i] == "1") selected |= 1;
                else if (tokens[i] == "R" || tokens[i] == "2") selected |= 2;
                else return fail(error, lineNumber, "Unsupported Channel selection; only stereo L/R, 1/2 and ALL/all are accepted.");
            }
            selectedChannels = selected;
            continue;
        }
        if (tokens[0] == "Preamp:")
        {
            double value = 0;
            if ((!channelPreamps && hasPreamp) || count != 3 || tokens[2] != "dB" || !number(tokens[1], value)
                || value < -24 || value > 0)
                return fail(error, lineNumber, channelPreamps ? "Each Preamp requires a value within -24 to 0 dB."
                                                            : "Require one Preamp: value dB, within -24 to 0 dB.");
            if (!onGrid(value, 100)) return fail(error, lineNumber, "Preamp requires the native 0.01 dB grid.");
            if (channelPreamps)
            {
                const int addition = int(std::llround(value * 100));
                for (std::size_t channel = 0; channel < 2; ++channel)
                    if (selectedChannels & (1u << channel))
                    {
                        const int total = channelPreamps->hundredths[channel] + addition;
                        if (total < -2400) return fail(error, lineNumber, "Summed Preamp for each channel must remain within -24 to 0 dB.");
                        channelPreamps->hundredths[channel] = total;
                    }
            }
            else preamp = value;
            hasPreamp = true;
            continue;
        }
        if (tokens[0] != "Filter" || count != 12 || tokens[1].empty() || tokens[1].back() != ':'
            || (tokens[2] != "ON" && tokens[2] != "OFF") || tokens[4] != "Fc" || tokens[6] != "Hz"
            || tokens[7] != "Gain" || tokens[9] != "dB" || tokens[10] != "Q")
            return fail(error, lineNumber, "Supported filter syntax: Filter n: ON/OFF PK/LSC/HSC Fc value Hz Gain value dB Q value.");
        if (recordCount == maxRecords) return fail(error, lineNumber, "EQ text exceeds 64 filter records.");
        auto id = tokens[1]; id.remove_suffix(1);
        std::uint32_t identifier = 0;
        const auto parsedId = std::from_chars(id.data(), id.data() + id.size(), identifier);
        if (id.empty() || parsedId.ec != std::errc() || parsedId.ptr != id.data() + id.size() || identifier == 0
            || (!channelPreamps && std::find(numbers.begin(), numbers.begin() + std::ptrdiff_t(recordCount), identifier)
                != numbers.begin() + std::ptrdiff_t(recordCount)))
            return fail(error, lineNumber, channelPreamps ? "Filter numbers must be positive 32-bit integers."
                                                        : "Filter numbers must be positive, unique 32-bit integers.");
        numbers[recordCount++] = identifier;
        Filter filter; filter.line = lineNumber; filter.enabled = tokens[2] == "ON";
        filter.channels = selectedChannels;
        if (tokens[3] == "PK") filter.type = EqBandType::bell;
        else if (tokens[3] == "LSC") filter.type = EqBandType::lowShelf;
        else if (tokens[3] == "HSC") filter.type = EqBandType::highShelf;
        else return fail(error, lineNumber, "Unsupported filter type; only PK, LSC and HSC are accepted.");
        if (!number(tokens[5], filter.hz) || filter.hz < 20 || filter.hz > 20000
            || !number(tokens[8], filter.gain) || filter.gain < -12 || filter.gain > 12
            || !number(tokens[11], filter.q) || filter.q < .3 || filter.q > 8)
            return fail(error, lineNumber, "Require finite Fc 20-20000 Hz, Gain -12 to 12 dB and Q 0.3-8.");
        if (!onGrid(filter.hz, 1) || !onGrid(filter.gain, 100))
            return fail(error, lineNumber, "Fc requires the native 1 Hz grid; Gain requires the native 0.01 dB grid.");
        if (filter.type == EqBandType::bell)
        {
            if (!onGrid(filter.q, 1000)) return fail(error, lineNumber, "Bell Q requires the native 0.001 grid.");
        }
        else if (std::abs(filter.q - std::sqrt(.5)) > 1e-12 && !onGrid(filter.q,1000))
            return fail(error, lineNumber, "Shelf Q requires the native 0.001 grid, or exact sqrt(0.5) within 1e-12.");
        filters.push_back(filter);
    }
    if (!hasPreamp) return fail(error, 0, channelPreamps ? "Require at least one Preamp command."
                                                     : "Require exactly one Preamp command.");
    if (std::none_of(filters.begin(), filters.end(), [](const Filter& filter) { return filter.enabled; }))
        return fail(error, 0, "Require at least one enabled supported filter.");
    return true;
}
struct Packed { EqSettings eq; std::optional<QShelfSettings> shelf; };
bool pack(const std::vector<Filter>& filters, double preamp,
          std::vector<Packed>& settings, juce::String& error)
{
    int bells = 0;
    bool occupied = false, terminated = false;
    for (const auto& filter : filters)
    {
        if (!filter.enabled) continue;
        if(filter.type!=EqBandType::bell && std::abs(filter.q-std::sqrt(.5))>1e-12)
        {
            // A first Q shelf needs a separate, neutral EQ for nonzero preamp.
            // Preserve attenuation BEFORE all filters and every slot boundary.
            if(settings.empty() && preamp!=0) settings.emplace_back();
            if(settings.size()==std::size_t(ProcessGraph::maxSlots))
                return fail(error,filter.line,"Filter order and preamp require more than eight native processors; entire import rejected.");
            Packed next; next.shelf=QShelfSettings{filter.type==EqBandType::highShelf,float(filter.hz),float(filter.gain),float(filter.q)};
            settings.push_back(std::move(next));bells=0;occupied=false;terminated=true;
            continue;
        }
        const bool fresh = settings.empty() || terminated
            || (filter.type == EqBandType::lowShelf && occupied)
            || (filter.type == EqBandType::bell && bells == 3);
        if (fresh)
        {
            if (settings.size() == std::size_t(ProcessGraph::maxSlots))
                return fail(error, filter.line, "Filter order requires more than eight native EQ processors; entire import rejected.");
            settings.emplace_back(); bells = 0; occupied = terminated = false;
        }
        const std::size_t band = filter.type == EqBandType::lowShelf ? 0
            : filter.type == EqBandType::highShelf ? 4 : std::size_t(++bells);
        settings.back().eq.bands[band].frequencyHz = float(filter.hz);
        settings.back().eq.bands[band].gainDb = float(filter.gain);
        if (filter.type == EqBandType::bell) settings.back().eq.bands[band].q = float(filter.q);
        occupied = true;
        if (filter.type == EqBandType::highShelf) terminated = true;
    }
    if(!settings.front().shelf) settings.front().eq.preampDb = float(preamp);
    return true;
}
bool configure(ParametricEqProcessor& effect, const EqSettings& settings)
{
    if (!effect.setParameterPlain("preamp", settings.preampDb)) return false;
    for (std::size_t band = 0; band < settings.bands.size(); ++band)
    {
        const auto id = "band" + juce::String(int(band + 1));
        const auto& values = settings.bands[band];
        if (!effect.setParameterPlain(id + "Hz", values.frequencyHz)
            || !effect.setParameterPlain(id + "Gain", values.gainDb)
            || (band > 0 && band < 4 && !effect.setParameterPlain(id + "Q", values.q))) return false;
    }
    return true;
}
std::unique_ptr<Slot> makeParametricSlot(const Packed& values, GraphicEqDesign::PhaseMode phase)
{
    using Phase = GraphicEqDesign::PhaseMode;
    if (values.shelf)
    {
        const auto base = juce::String(values.shelf->high ? "high-q-shelf" : "low-q-shelf");
        auto slot = PluginLibrary::builtin(base + (phase == Phase::shortLinearPhase ? "-linear-short"
            : phase == Phase::linearPhase ? "-linear" : ""));
        auto* shelf = slot ? dynamic_cast<QShelfProcessor*>(slot->processor.get()) : nullptr;
        if (shelf && shelf->setParameterPlain("frequencyHz", values.shelf->frequencyHz)
            && shelf->setParameterPlain("gainDb", values.shelf->gainDb) && shelf->setParameterPlain("shelfQ", values.shelf->q)) return slot;
        return {};
    }
    const auto id = phase == Phase::shortLinearPhase ? "parametric-eq-linear-short"
        : phase == Phase::linearPhase ? "parametric-eq-linear" : "parametric-eq";
    auto slot = PluginLibrary::builtin(id);
    auto* effect = slot ? dynamic_cast<ParametricEqProcessor*>(slot->processor.get()) : nullptr;
    if (effect && configure(*effect, values.eq)) return slot;
    return {};
}
juce::var channelSession(const std::vector<Filter>& filters, const ChannelPreamps& preamps,
                         std::string_view text, const juce::String& title, juce::String& error,
                         GraphicEqDesign::PhaseMode phase)
{
    ProcessGraph graph; graph.protection = false; graph.addLane();
    std::vector<ProcessGraph::RouteConnection> routes;
    juce::Array<juce::var> channels;
    int processorCount = 0;
    for (int channel = 0; channel < 2; ++channel)
    {
        std::vector<Filter> selected;
        for (const auto& filter : filters)
            if (filter.channels & (1u << channel)) selected.push_back(filter);
        const int enabled = int(std::count_if(selected.begin(), selected.end(), [](const Filter& filter) { return filter.enabled; }));
        const double preamp = double(preamps.hundredths[std::size_t(channel)]) / 100;
        std::vector<Packed> settings;
        if (enabled)
        { if (!pack(selected, preamp, settings, error)) return {}; }
        else if (preamp != 0)
        { settings.emplace_back(); settings.back().eq.preampDb = float(preamp); }
        auto& lane = *graph.lanes[std::size_t(channel)];
        lane.name = channel == 0 ? "Imported EQ L" : "Imported EQ R";
        juce::String previous = "INPUT";
        for (const auto& values : settings)
        {
            auto slot = makeParametricSlot(values, phase);
            if (!slot) { fail(error, 0, "Cannot configure native EQ or Q Shelf provider."); return {}; }
            routes.push_back({previous, channel, slot->instanceId, channel, 0});
            previous = slot->instanceId;
            lane.slots.push_back(std::move(slot));
        }
        // Only this channel enters its fader and reaches the corresponding
        // output. An empty chain is unity, not an implicit second stereo feed.
        routes.push_back({previous, channel, lane.instanceId, channel, 0});
        routes.push_back({lane.instanceId, channel, "OUTPUT", channel, 0});
        processorCount += int(settings.size());
        auto* detail = new juce::DynamicObject();
        detail->setProperty("label", channel == 0 ? "L" : "R");
        detail->setProperty("enabledFilters", enabled);
        detail->setProperty("processorCount", int(settings.size()));
        detail->setProperty("preampDb", preamp);
        channels.add(juce::var(detail));
    }
    error = graph.setRoutingConnections(routes);
    if (error.isNotEmpty()) return {};
    auto session = graph.session(&error);
    if (!session.isObject() || error.isNotEmpty()) return {};
    const auto importedTitle = title.isEmpty() ? juce::String("Imported EQ text") : title;
    session.getDynamicObject()->setProperty("name", importedTitle);
    auto* metadata = new juce::DynamicObject();
    metadata->setProperty("version", 3);
    metadata->setProperty("channelAware", true);
    if (GraphicEqDesign::isLinearPhase(phase)) metadata->setProperty("phaseMode", GraphicEqDesign::phaseKey(phase));
    metadata->setProperty("channels", juce::var(channels));
    metadata->setProperty("format", "Equalizer APO parametric text subset");
    metadata->setProperty("subset", "Initial ALL; explicit stereo Channel L/R/1/2/ALL/all and space lists; summed selected-channel Preamp; numbered ON/OFF PK/LSC/HSC with explicit Fc/Gain/Q. Filter labels do not determine order or uniqueness.");
    metadata->setProperty("provenance", referenceUrl);
    metadata->setProperty("title", importedTitle);
    metadata->setProperty("sourceText", juce::String::fromUTF8(text.data(), int(text.size())));
    metadata->setProperty("filterRecords", int(filters.size()));
    metadata->setProperty("enabledFilters", int(std::count_if(filters.begin(), filters.end(), [](const Filter& filter) { return filter.enabled; })));
    metadata->setProperty("processorCount", processorCount);
    metadata->setProperty("description", "Strict stereo subset, original source retained; each channel preserves its applied filter order. Native Fc 1 Hz, Gain/Preamp 0.01 dB, Q 0.001 (exact sqrt(0.5) shelves excepted); ranges Fc 20-20000 Hz, Gain -12..12 dB, summed Preamp -24..0 dB, Q 0.3..8. Eight native slots per channel, including any separate preamp slot. Native DSP caps effective Fc at 0.45*sampleRate; not general AutoEq compatibility or calibration.");
    session.getDynamicObject()->setProperty("eqTextImport", juce::var(metadata));
    return session;
}
}

juce::var makeEqTextSession(std::string_view text, const juce::String& title, juce::String& error, GraphicEqDesign::PhaseMode phase)
{
    error.clear();
    try
    {
        if (title.getNumBytesAsUTF8() > 4096)
        { fail(error, 0, "Imported title exceeds 4096 UTF-8 bytes."); return {}; }
        if (!GraphicEqDesign::validPhase(phase)) { error = "Unsupported GraphicEQ phase."; return {}; }
        if (hasGraphicCommand(text)) return graphicSession(text, title, error, phase);
        std::vector<Filter> filters; double preamp = 0;
        ChannelPreamps preamps;
        const bool channelAware = hasChannelCommand(text);
        if (!parse(text, filters, preamp, error, channelAware ? &preamps : nullptr)) return {};
        if (channelAware) return channelSession(filters, preamps, text, title, error, phase);
        std::vector<Packed> settings;
        if (!pack(filters, preamp, settings, error)) return {};
        ProcessGraph graph; graph.protection = false;
        const auto importedTitle = title.isEmpty() ? juce::String("Imported EQ text") : title;
        graph.lanes[0]->name = "Imported EQ";
        for (const auto& values : settings)
        {
            auto slot = makeParametricSlot(values, phase);
            if (!slot) { fail(error, 0, "Cannot configure native EQ or Q Shelf provider."); return {}; }
            graph.lanes[0]->slots.push_back(std::move(slot));
        }
        auto session = graph.session(&error);
        if (!session.isObject() || error.isNotEmpty()) return {};
        session.getDynamicObject()->setProperty("name", importedTitle);
        auto* metadata = new juce::DynamicObject();
        metadata->setProperty("version", 2);
        if (GraphicEqDesign::isLinearPhase(phase)) metadata->setProperty("phaseMode", GraphicEqDesign::phaseKey(phase));
        metadata->setProperty("format", "Equalizer APO parametric text subset");
        metadata->setProperty("subset", "One Preamp; numbered ON/OFF PK/LSC/HSC with explicit Fc/Gain/Q. Real shelf Q uses dedicated providers; exact sqrt(0.5) retains S=1 EQ.");
        metadata->setProperty("provenance", referenceUrl);
        metadata->setProperty("title", importedTitle);
        metadata->setProperty("sourceText", juce::String::fromUTF8(text.data(), int(text.size())));
        metadata->setProperty("filterRecords", int(filters.size()));
        metadata->setProperty("enabledFilters", int(std::count_if(filters.begin(), filters.end(), [](const Filter& filter) { return filter.enabled; })));
        metadata->setProperty("processorCount", int(settings.size()));
        metadata->setProperty("preampDb", preamp);
        metadata->setProperty("description", "Strict subset, original source retained; enabled filters preserve source order. Native Fc 1 Hz, Gain/Preamp 0.01 dB, Q 0.001 (exact sqrt(0.5) shelves excepted); ranges Fc 20-20000 Hz, Gain -12..12 dB, Preamp -24..0 dB, Q 0.3..8. Nonzero preamp before an initial real-Q shelf consumes a separate EQ slot; eight slots total. Native DSP caps effective Fc at 0.45*sampleRate; not general AutoEq compatibility or calibration.");
        session.getDynamicObject()->setProperty("eqTextImport", juce::var(metadata));
        return session;
    }
    catch (const std::exception&)
    { error = "EQ text import failed during native graph construction; no session produced."; }
    catch (...)
    { error = "EQ text import failed; no session produced."; }
    return {};
}

juce::String insertEqTextAt(ProcessGraph& graph, const juce::String& anchor, std::string_view text,
                           const juce::String& title, double processingRate, int processingBlock, GraphicEqDesign::PhaseMode phase, int requestedPort)
{
    try
    {
        // The unchanged setter exposes the same prepared/resourcesLive guard
        // as cable edits. Unlike release/prepare, it touches no existing DSP.
        if (const auto error = graph.setOversamplingFactor(graph.getOversamplingFactor()); error.isNotEmpty()) return error;
        if (!std::isfinite(processingRate) || processingRate < 8000 || processingRate > 384000
            || processingBlock <= 0 || processingBlock > ProcessGraph::maxFrames)
            return "Invalid internal processing rate or block size for EQ insertion.";
        const auto endpoints = graph.routingEndpoints();
        const auto owner = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint) { return endpoint.id == anchor; });
        if (owner == endpoints.end() || anchor == ProcessGraph::inputMachineId || anchor == ProcessGraph::sumMachineId)
            return "Unavailable EQ insertion point.";
        if (owner->kind == PatchGraph::Kind::processor)
        {
            const auto& lane = owner->lane < 0 ? graph.master : *graph.lanes[std::size_t(owner->lane)];
            if (owner->slot < 0 || std::size_t(owner->slot) >= lane.slots.size() || !lane.slots[std::size_t(owner->slot)]->processor)
                return "Restore the missing machine before inserting EQ at its input.";
        }
        const auto originalRoutes = graph.routingConnections();
        if (const auto error = graph.validateRoutingConnections(originalRoutes); error.isNotEmpty()) return error;
        juce::String previous; int inputPort = -1, incoming = 0, mask = 0;
        for (const auto& edge : originalRoutes) if (edge.destination == anchor && (requestedPort < 0 || edge.inputPort == requestedPort))
        {
            if (edge.sourceChannel < 0 || edge.sourceChannel > 1 || edge.sourceChannel != edge.destinationChannel
                || (previous.isNotEmpty() && edge.source != previous) || (inputPort >= 0 && edge.inputPort != inputPort))
                return "EQ insertion requires one unique same-source stereo input pair.";
            previous = edge.source; inputPort = edge.inputPort; ++incoming; mask |= 1 << edge.sourceChannel;
        }
        if (incoming != 2 || mask != 3) return "EQ insertion requires one unique same-source stereo input pair.";

        juce::String error;
        const auto imported = makeEqTextSession(text, title, error, phase);
        if (!imported.isObject() || error.isNotEmpty()) return error.isNotEmpty() ? error : juce::String("Cannot create native EQ fragment.");
        const auto addition = std::size_t(imported["lanes"].size());
        if (addition < 1 || addition > 2 || graph.lanes.size() + addition > std::size_t(ProcessGraph::maxLanes))
            return "EQ insertion exceeds the eight-channel graph capacity.";
        PluginLibrary library; auto fragment = std::make_unique<ProcessGraph>();
        if (const auto failure = fragment->loadSession(imported, library); failure.isNotEmpty()) return failure;
        // The no-Channel parser's automatic sum belongs to its private graph.
        // Collapse that one-lane sum into the fragment OUTPUT before mapping;
        // it must never become an extra feed into the caller's shared MIX.
        auto fragmentRoutes = fragment->routingConnections();
        if (!fragment->hasExplicitRouting())
        {
            fragmentRoutes.erase(std::remove_if(fragmentRoutes.begin(), fragmentRoutes.end(),
                [](const auto& edge) { return edge.source == ProcessGraph::sumMachineId; }), fragmentRoutes.end());
            for (auto& edge : fragmentRoutes) if (edge.destination == ProcessGraph::sumMachineId)
            { edge.destination = ProcessGraph::outputMachineId; edge.inputPort = 0; }
            if (const auto failure = fragment->setRoutingConnections(fragmentRoutes); failure.isNotEmpty()) return failure;
        }
        juce::StringArray identities;
        for (const auto& endpoint : endpoints) identities.add(endpoint.id);
        for (auto& lane : fragment->lanes)
        {
            const auto fresh = [&](const juce::String& id)
            { if (identities.contains(id)) return false; identities.add(id); return true; };
            if (!fresh(lane->instanceId)) return "EQ fragment machine identity collides with the existing graph.";
            for (const auto& slot : lane->slots)
            {
                if (!slot || !slot->processor || (!dynamic_cast<ParametricEqProcessor*>(slot->processor.get())
                    && !dynamic_cast<QShelfProcessor*>(slot->processor.get())
                    && !dynamic_cast<GraphicEqProcessor*>(slot->processor.get()))) return "EQ fragment contains an unavailable or non-EQ provider.";
                if (!fresh(slot->instanceId)) return "EQ fragment machine identity collides with the existing graph.";
            }
            if (!lane->sessionRecord.isObject()) lane->sessionRecord = juce::var(new juce::DynamicObject());
            lane->sessionRecord.getDynamicObject()->setProperty("eqTextImport", imported["eqTextImport"].clone());
        }
        if (const auto failure = fragment->prepare(processingRate, processingBlock); failure.isNotEmpty()) return failure;
        fragment->stop(); // Only new native processors/observations are released.
        const auto preparedFragment = fragment->session(&error);
        if (error.isNotEmpty() || !preparedFragment.isObject()) return error.isNotEmpty() ? error : juce::String("Cannot save prepared EQ fragment.");
        auto prospective = graph.session(&error);
        if (error.isNotEmpty() || !prospective.isObject()) return error.isNotEmpty() ? error : juce::String("Cannot capture current graph for EQ insertion.");

        std::vector<ProcessGraph::RouteConnection> routes; routes.reserve(originalRoutes.size() + fragmentRoutes.size());
        juce::Array<juce::var> records;
        const auto addRecord = [&](const ProcessGraph::RouteConnection& edge, juce::var record = {})
        {
            if (!record.isObject()) record = juce::var(new juce::DynamicObject());
            auto* object = record.getDynamicObject(); object->setProperty("source", edge.source);
            object->setProperty("sourceChannel", edge.sourceChannel); object->setProperty("destination", edge.destination);
            object->setProperty("destinationChannel", edge.destinationChannel); object->setProperty("inputPort", edge.inputPort);
            routes.push_back(edge); records.add(record);
        };
        const auto* priorRecords = prospective["routing"]["connections"].getArray();
        for (std::size_t i = 0; i < originalRoutes.size(); ++i)
            if (originalRoutes[i].destination != anchor || originalRoutes[i].inputPort != inputPort)
                addRecord(originalRoutes[i], priorRecords && i < std::size_t(priorRecords->size()) ? priorRecords->getReference(int(i)).clone() : juce::var());
        for (auto edge : fragmentRoutes)
        {
            if (edge.source == ProcessGraph::inputMachineId) edge.source = previous;
            if (edge.destination == ProcessGraph::outputMachineId) { edge.destination = anchor; edge.inputPort = inputPort; }
            addRecord(edge);
        }
        auto routing = prospective["routing"].isObject() ? prospective["routing"].clone() : juce::var(new juce::DynamicObject());
        routing.getDynamicObject()->setProperty("connections", juce::var(records));
        prospective.getDynamicObject()->setProperty("schema", 3); prospective.getDynamicObject()->setProperty("routing", routing);
        for (const auto& lane : *preparedFragment["lanes"].getArray()) prospective["lanes"].getArray()->add(lane.clone());
        if (!session::shape(prospective) || juce::JSON::toString(prospective).getNumBytesAsUTF8() > 32 * 1024 * 1024)
            return "EQ insertion exceeds the session or routing document limit.";

        // No existing lane/slot/processor is moved or recreated. Reserve first;
        // all subsequent unique_ptr appends and rollback removals are noexcept.
        graph.lanes.reserve(graph.lanes.size() + addition);
        struct AppendGuard
        {
            ProcessGraph& target; std::size_t count; bool committed = false;
            ~AppendGuard() { if (!committed) target.lanes.resize(count); }
        } rollback{graph, graph.lanes.size()};
        for (auto& lane : fragment->lanes) graph.lanes.push_back(std::move(lane));
        // setRoutingConnections validates/allocates before adopting. On failure
        // its old explicit/automatic routing and metadata remain authoritative.
        if (const auto failure = graph.setRoutingConnections(routes); failure.isNotEmpty()) return failure;
        rollback.committed = true; return {};
    }
    catch (...) { return "EQ insertion failed during native preparation or allocation. Original graph retained."; }
}
}
