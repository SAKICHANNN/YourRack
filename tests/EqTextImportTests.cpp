#include "audio/EqTextImport.h"
#include "audio/ParametricEqProcessor.h"
#include "audio/QShelfProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/SampleRates.h"
#include "audio/ColorProcessor.h"
#include "audio/MatrixIrProcessor.h"
#include "audio/GraphicEqProcessor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstring>
#include <numbers>
#include <string>
#include <vector>

namespace aura
{
namespace
{
constexpr const char* oneFilter = "Preamp: -7 dB\nFilter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1\n";
constexpr const char* shelfQ = "0.7071067811865476";
std::string filter(int id, const char* type = "PK", const char* q = "1", bool enabled = true)
{
    return "Filter " + std::to_string(id) + ": " + (enabled ? "ON " : "OFF ") + type
        + " Fc 1000 Hz Gain -3 dB Q " + q + "\n";
}
bool statesMatch(const juce::var& first, const juce::var& second)
{
    const auto* a = first["lanes"][0]["slots"].getArray();
    const auto* b = second["lanes"][0]["slots"].getArray();
    if (!a || !b || a->size() != b->size()) return false;
    for (int i = 0; i < a->size(); ++i)
        if (a->getReference(i)["state"].toString() != b->getReference(i)["state"].toString()) return false;
    return true;
}
bool decodeSlot(const juce::var& document, int slot, EqSettings& settings)
{
    juce::MemoryBlock bytes;
    if (!bytes.fromBase64Encoding(document["lanes"][0]["slots"][slot]["state"].toString())) return false;
    return ParametricEqKernel::decodeState(bytes.getData(), bytes.getSize(), settings);
}
struct ReferenceFilter
{
    char type = 'P';
    double hz = 1000, gain = 0, q = 1;
};
struct ReferenceSection
{
    std::array<double, 3> b{1, 0, 0}, a{1, 0, 0};
    std::array<std::array<double, 4>, 2> memory{};
    ReferenceSection(const ReferenceFilter& filter, double rate)
    {
        if (filter.gain == 0) return;
        const double w = 2 * std::numbers::pi * std::min(filter.hz, .45 * rate) / rate;
        const double c = std::cos(w), s = std::sin(w), A = std::pow(10., filter.gain / 40.);
        // Independent source-Q RBJ equations. Production shelves ignore Q and
        // use S=1; accepted source Q=sqrt(0.5) makes those equations equivalent.
        const double alpha = s / (2 * filter.q), t = 2 * std::sqrt(A) * alpha;
        if (filter.type == 'P')
        {
            b = {1 + alpha * A, -2 * c, 1 - alpha * A};
            a = {1 + alpha / A, -2 * c, 1 - alpha / A};
        }
        else if (filter.type == 'L')
        {
            b = {A * ((A + 1) - (A - 1) * c + t), 2 * A * ((A - 1) - (A + 1) * c), A * ((A + 1) - (A - 1) * c - t)};
            a = {(A + 1) + (A - 1) * c + t, -2 * ((A - 1) + (A + 1) * c), (A + 1) + (A - 1) * c - t};
        }
        else
        {
            b = {A * ((A + 1) + (A - 1) * c + t), -2 * A * ((A - 1) + (A + 1) * c), A * ((A + 1) + (A - 1) * c - t)};
            a = {(A + 1) - (A - 1) * c + t, 2 * ((A - 1) - (A + 1) * c), (A + 1) - (A - 1) * c - t};
        }
        const double a0 = a[0];
        for (std::size_t i = 0; i < 3; ++i) { b[i] /= a0; a[i] /= a0; }
    }
    double tick(std::size_t channel, double input)
    {
        auto& h = memory[channel];
        // Direct form I, independent of native transposed direct form II.
        const double output = b[0] * input + b[1] * h[0] + b[2] * h[1] - a[1] * h[2] - a[2] * h[3];
        h[1] = h[0]; h[0] = input; h[3] = h[2]; h[2] = output;
        return output;
    }
};
struct ReferenceStage
{
    std::vector<ReferenceSection> sections;
    double preamp = 1;
    ReferenceStage(const std::array<ReferenceFilter, 5>& filters, double gain, double rate)
        : preamp(std::pow(10., gain / 20.))
    {
        for (const auto& f : filters) sections.emplace_back(f, rate);
    }
    float tick(std::size_t channel, float input)
    {
        double output = input * preamp;
        for (auto& section : sections) output = section.tick(channel, output);
        return float(output); // Native slot boundary, not a hidden double chain.
    }
};
const std::array<ReferenceFilter, 5> unity{{{'L',80,0, std::sqrt(.5)}, {'P',300,0,1},
    {'P',1000,0,1}, {'P',3000,0,1}, {'H',8000,0,std::sqrt(.5)}}};
bool renderChannelSession(const juce::var& session, const juce::AudioBuffer<float>& input,
                          juce::AudioBuffer<float>& output, juce::var& captured, bool variedBlocks = true)
{
    PluginLibrary library;
    auto graph = std::make_unique<ProcessGraph>();
    if (graph->loadSession(session, library).isNotEmpty() || !graph->hasExplicitRouting()
        || graph->prepare(48000, 127).isNotEmpty() || graph->pdcLatency != 0) return false;
    output.setSize(2, input.getNumSamples());
    const std::array<int, 6> chunks{1,31,127,7,509,17};
    int position = 0; std::size_t index = 0;
    while (position < input.getNumSamples())
    {
        const int frames = std::min(variedBlocks ? chunks[index++ % chunks.size()] : 127,
                                    input.getNumSamples() - position);
        const float* in[]{input.getReadPointer(0, position), input.getReadPointer(1, position)};
        float* out[]{output.getWritePointer(0, position), output.getWritePointer(1, position)};
        graph->process(in, 2, out, 2, frames); position += frames;
    }
    graph->stop(); juce::String error;
    captured = graph->session(&error);
    return error.isEmpty() && captured.isObject();
}
bool channelStatesMatch(const juce::var& first, const juce::var& second)
{
    if (first["lanes"].size() != 2 || second["lanes"].size() != 2
        || juce::JSON::toString(first["routing"]) != juce::JSON::toString(second["routing"])) return false;
    for (int channel = 0; channel < 2; ++channel)
    {
        const auto& a = first["lanes"][channel]["slots"];
        const auto& b = second["lanes"][channel]["slots"];
        if (a.size() != b.size()) return false;
        for (int slot = 0; slot < a.size(); ++slot)
            if (a[slot]["state"].toString() != b[slot]["state"].toString()
                || a[slot]["builtin"].toString() != b[slot]["builtin"].toString()) return false;
    }
    return juce::JSON::toString(first["eqTextImport"]) == juce::JSON::toString(second["eqTextImport"]);
}
std::unique_ptr<ProcessGraph> insertionFixture(PluginLibrary& library, bool coloured)
{
    auto graph = std::make_unique<ProcessGraph>(); graph->protection = false; graph->addLane();
    if (coloured)
    {
        auto slot = library.builtin("harmonic-color-4x");
        auto* colour = slot ? dynamic_cast<ColorProcessor*>(slot->processor.get()) : nullptr;
        if (!colour || !colour->setParameterPlain("drive", 3.25f) || !colour->setParameterPlain("mix", .37f)) return {};
        graph->lanes[0]->slots.push_back(std::move(slot));
    }
    auto irSlot = library.builtin("matrix-ir");
    auto* ir = irSlot ? dynamic_cast<MatrixIrProcessor*>(irSlot->processor.get()) : nullptr;
    IrAsset asset; asset.sourceRate = 48000; asset.metadata = {"Insertion fixture", "synthetic only", "three-tap stereo matrix"};
    for (auto& path : asset.matrix) path.resize(3);
    asset.matrix[0][0] = .75f; asset.matrix[1][2] = .125f;
    asset.matrix[2][1] = -.0625f; asset.matrix[3][0] = .5f;
    std::string irError;
    if (!ir || !ir->setOriginalAsset(asset, irError) || !ir->setParameterPlain("mix", 100)) return {};
    graph->lanes[0]->slots.push_back(std::move(irSlot));
    auto parallel = library.builtin("Trim");
    auto* trim = parallel ? dynamic_cast<Builtin*>(parallel->processor.get()) : nullptr;
    if (!trim) return {};
    *trim->amount = -12; graph->lanes[1]->slots.push_back(std::move(parallel));
    graph->lanes[0]->name = "Existing room"; graph->lanes[1]->name = "Existing parallel";
    graph->master.gainDb = coloured ? -11.25f : -6.f;
    if (coloured)
    {
        graph->sourceGainDb = -2.1f; graph->lanes[0]->gainDb = -4.5f; graph->lanes[0]->pan = .17f;
        graph->lanes[1]->gainDb = -8.25f; graph->lanes[1]->pan = -.23f;
        if (graph->setOversamplingFactor(2).isNotEmpty()) return {};
    }
    std::vector<ProcessGraph::RouteConnection> routes;
    const auto stereo = [&](const juce::String& from, const juce::String& to, int port = 0)
    { for (int channel = 0; channel < 2; ++channel) routes.push_back({from, channel, to, channel, port}); };
    juce::String previous = "INPUT";
    for (const auto& slot : graph->lanes[0]->slots) { stereo(previous, slot->instanceId); previous = slot->instanceId; }
    stereo(previous, graph->lanes[0]->instanceId, 3); stereo(graph->lanes[0]->instanceId, "MIX", 0);
    stereo("INPUT", graph->lanes[1]->slots[0]->instanceId); stereo(graph->lanes[1]->slots[0]->instanceId, graph->lanes[1]->instanceId, 2);
    stereo(graph->lanes[1]->instanceId, "MIX", 1); stereo("MIX", "OUTPUT");
    if (graph->setRoutingConnections(routes).isNotEmpty()) return {};
    juce::String error; auto document = graph->session(&error); if (error.isNotEmpty()) return {};
    document.getDynamicObject()->setProperty("futureRoot", "retain root extension");
    auto* rootImport = new juce::DynamicObject(); rootImport->setProperty("sourceText", "existing root provenance");
    document.getDynamicObject()->setProperty("eqTextImport", juce::var(rootImport));
    auto* presentation = new juce::DynamicObject(); presentation->setProperty("futureDisplay", "retain cabinet extension");
    document.getDynamicObject()->setProperty("cabinetPresentation", juce::var(presentation));
    document["lanes"][0].getDynamicObject()->setProperty("futureLane", "retain lane extension");
    document["lanes"][0]["slots"][0].getDynamicObject()->setProperty("futureMachine", "retain machine extension");
    document["routing"].getDynamicObject()->setProperty("futureRouting", "retain routing extension");
    document["routing"]["connections"][0].getDynamicObject()->setProperty("futureCable", "retain cable extension");
    if (graph->loadSession(document, library).isNotEmpty()) return {};
    return graph;
}
std::vector<const void*> insertionIdentities(const ProcessGraph& graph)
{
    std::vector<const void*> result;
    for (const auto& lane : graph.lanes)
    {
        result.push_back(lane.get());
        for (const auto& slot : lane->slots) { result.push_back(slot.get()); result.push_back(slot->processor.get()); }
    }
    for (const auto& slot : graph.master.slots) { result.push_back(slot.get()); result.push_back(slot->processor.get()); }
    return result;
}
void renderInsertionGraph(ProcessGraph& graph, const juce::AudioBuffer<float>& input, juce::AudioBuffer<float>& output)
{
    output.setSize(2, input.getNumSamples());
    for (int position = 0; position < input.getNumSamples();)
    {
        const int frames = std::min(127, input.getNumSamples() - position);
        const float* in[]{input.getReadPointer(0, position), input.getReadPointer(1, position)};
        float* out[]{output.getWritePointer(0, position), output.getWritePointer(1, position)};
        graph.process(in, 2, out, 2, frames); position += frames;
    }
}
}

juce::var runEqTextImportTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool ok)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", ok);
        cases.add(juce::var(item)); failed += !ok;
    };
    juce::String error;
    {
        const std::string curve = "Preamp: -6 dB\nGraphicEQ: 20 0; 20000 0\n";
        const auto minimum = makeEqTextSession(curve, "Legacy curve", error);
        check("ordinary curve import retains legacy metadata and minimum phase", minimum.isObject()
            && error.isEmpty() && int(minimum["eqTextImport"]["version"]) == 4
            && minimum["eqTextImport"]["phaseMode"].isVoid());
        const auto linear = makeEqTextSession(curve, "Linear curve", error, GraphicEqDesign::PhaseMode::linearPhase);
        check("explicit linear import records phase without changing source", linear.isObject() && error.isEmpty()
            && int(linear["eqTextImport"]["version"]) == 5
            && linear["eqTextImport"]["phaseMode"].toString() == "linear"
            && linear["eqTextImport"]["sourceText"].toString().toStdString() == curve);
        PluginLibrary phaseLibrary; ProcessGraph phaseGraph;
        bool loaded = phaseGraph.loadSession(linear, phaseLibrary).isEmpty() && !phaseGraph.hasMissing();
        auto* processor = loaded && !phaseGraph.lanes[0]->slots.empty()
            ? dynamic_cast<GraphicEqProcessor*>(phaseGraph.lanes[0]->slots[0]->processor.get()) : nullptr;
        check("imported linear curve reaches actual processor and graph PDC", loaded && processor
            && processor->phaseMode() == GraphicEqProcessor::PhaseMode::linearPhase
            && phaseGraph.prepare(48000, 256).isEmpty() && processor->isPrepared()
            && processor->firGroupDelaySamples() > 0
            && phaseGraph.pdcLatency == int(256 + processor->firGroupDelaySamples()));
        const auto roundtrip = phaseGraph.session(&error);
        check("linear import source and phase state survive session save", error.isEmpty()
            && statesMatch(linear, roundtrip)
            && roundtrip["eqTextImport"]["phaseMode"].toString() == "linear");
        ProcessGraph insertion;
        auto trim = phaseLibrary.builtin("Trim");
        const auto anchor = trim->instanceId;
        auto* original = trim->processor.get();
        insertion.lanes[0]->slots.push_back(std::move(trim));
        const auto inserted = insertEqTextAt(insertion, anchor, curve, "Linear insertion", 48000, 256, GraphicEqDesign::PhaseMode::linearPhase);
        auto* insertedCurve = inserted.isEmpty() && insertion.lanes.size() == 2 && !insertion.lanes[1]->slots.empty()
            ? dynamic_cast<GraphicEqProcessor*>(insertion.lanes[1]->slots[0]->processor.get()) : nullptr;
        check("rack linear import inserts actual phase processor and preserves existing machine", inserted.isEmpty()
            && insertedCurve && insertedCurve->phaseMode() == GraphicEqProcessor::PhaseMode::linearPhase
            && insertion.lanes[0]->slots[0]->processor.get() == original);
        for (const bool shorter : {false, true})
        {
            const auto mode = shorter ? GraphicEqDesign::PhaseMode::shortLinearPhase : GraphicEqDesign::PhaseMode::linearPhase;
            const std::string channelText = std::string("Channel: L\n") + oneFilter;
            const auto imported = makeEqTextSession(channelText, "Linear left", error, mode);
            ProcessGraph graph;
            bool good = imported.isObject() && error.isEmpty() && graph.loadSession(imported, phaseLibrary).isEmpty()
                && imported["eqTextImport"]["sourceText"].toString().toStdString() == channelText;
            auto* peq = good ? dynamic_cast<ParametricEqProcessor*>(graph.lanes[0]->slots[0]->processor.get()) : nullptr;
            good = good && peq && peq->prefersShorterFir() == shorter && graph.prepare(48000, 256).isEmpty();
            if (good)
            {
                const auto taps = peq->linearPreparedImpulse();
                const auto delay = graph.pdcLatency;
                good = !taps.empty() && delay == peq->getLatencySamples() && peq->settings().preampDb == -7
                    && peq->settings().bands[1].frequencyHz == 1000 && peq->settings().bands[1].gainDb == -3;
                for (int offset = 0; offset <= delay + 256; offset += 256)
                {
                    juce::AudioBuffer<float> block(2, 256);
                    block.clear();
                    if (offset == 0) { block.setSample(0, 0, .125f); block.setSample(1, 0, -.25f); }
                    graph.process(block.getArrayOfReadPointers(), 2, block.getArrayOfWritePointers(), 2, 256);
                    for (int i = 0; i < 256; ++i)
                    {
                        const int n = offset + i, tap = n - int(MatrixConvolver::latencySamples);
                        const float expected = tap >= 0 && size_t(tap) < taps.size() ? .125f * taps[size_t(tap)] : 0.f;
                        good &= std::abs(block.getSample(0, i) - expected) < 2e-6f
                            && std::abs(block.getSample(1, i) - (n == delay ? -.25f : 0.f)) < 2e-6f;
                    }
                }
            }
            check(juce::String(shorter ? "short" : "normal") + " linear parametric import renders FIR and aligns untouched right", good);
        }
        for (const bool high : {false, true}) for (const bool shorter : {false, true})
        {
            const auto phase = shorter ? GraphicEqDesign::PhaseMode::shortLinearPhase : GraphicEqDesign::PhaseMode::linearPhase;
            const auto imported = makeEqTextSession(std::string("Preamp: 0 dB\n") + filter(1, high ? "HSC" : "LSC", "1.25"),
                                                     "Variable-Q shelf", error, phase);
            ProcessGraph graph;
            bool good = imported.isObject() && error.isEmpty() && graph.loadSession(imported, phaseLibrary).isEmpty();
            auto* shelf = good ? dynamic_cast<QShelfProcessor*>(graph.lanes[0]->slots[0]->processor.get()) : nullptr;
            good = good && shelf && shelf->isLinear() && shelf->settings().q == 1.25f && graph.prepare(48000, 256).isEmpty();
            if (good)
            {
                const int delay = graph.pdcLatency;
                good = delay == shelf->getLatencySamples() && delay > 256
                    && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::finite;
                std::vector<float> impulse(size_t(delay * 2 + 512));
                juce::AudioBuffer<float> block(2, 256);
                for (size_t offset = 0; offset < impulse.size(); offset += 256)
                {
                    block.clear();
                    if (!offset) block.setSample(0, 0, .125f);
                    const auto count = int(std::min(size_t(256), impulse.size() - offset));
                    graph.process(block.getArrayOfReadPointers(), 2, block.getArrayOfWritePointers(), 2, count);
                    for (int i = 0; i < count; ++i)
                    {
                        impulse[offset + size_t(i)] = block.getSample(0, i);
                        good &= std::abs(block.getSample(1, i)) < 2e-6;
                    }
                }
                const ReferenceSection target({high ? 'H' : 'L', 1000, -3, 1.25}, 48000);
                for (const double hz : {100., 630., 1000., 1400., 6000.})
                {
                    const auto angle = 2 * std::numbers::pi * hz / 48000;
                    const auto z = std::polar(1., -angle);
                    const auto expected = std::abs((target.b[0] + target.b[1] * z + target.b[2] * z * z)
                        / (target.a[0] + target.a[1] * z + target.a[2] * z * z));
                    std::complex<double> actual{};
                    for (size_t n = 0; n < impulse.size(); ++n)
                        actual += double(impulse[n]) * 8. * std::polar(1., -angle * (double(n) - delay));
                    good &= std::abs(20 * std::log10(std::abs(actual) / expected)) < .10 && std::abs(actual.imag()) < 1e-5;
                }
                const auto saved = graph.session(&error);
                good &= error.isEmpty() && statesMatch(imported, saved);
            }
            check(juce::String(shorter ? "short" : "normal") + (high ? " high" : " low")
                + " variable-Q shelf import preserves the reference magnitude and FIR phase", good);
        }
        error.clear();
    }
    auto document = makeEqTextSession(oneFilter, "Test EQ import", error);
    check("strict subset creates standard native one-lane session", document.isObject() && error.isEmpty()
        && int(document["schema"]) == 2 && document["lanes"].size() == 1 && document["lanes"][0]["slots"].size() == 1
        && document["lanes"][0]["slots"][0]["builtin"].toString() == "parametric-eq"
        && document["lanes"][0]["slots"][0]["identity"]["builtinVersion"] == juce::var(1)
        && !bool(document["protection"]) && document["master"]["slots"].size() == 0);
    check("metadata retains source title and bounded subset details", document["name"].toString() == "Test EQ import"
        && document["eqTextImport"]["sourceText"].toString().toStdString() == oneFilter
        && int(document["eqTextImport"]["enabledFilters"]) == 1 && int(document["eqTextImport"]["processorCount"]) == 1
        && document["eqTextImport"]["description"].toString().contains("0.45*sampleRate"));
    const std::string decorated = std::string("\xef\xbb\xbf") + "# UTF-8 comment: \xe9\x9f\xb3\xe4\xb9\x90\r\n\tPreamp: -7.00 dB # attenuation\r\n\r\n"
        + "Filter 7: OFF PK Fc 250 Hz Gain 1.2 dB Q 0.75\r\nFilter 42: ON PK Fc 1000 Hz Gain -3 dB Q 1\r\n";
    const auto decoratedSession = makeEqTextSession(decorated, "Decorated", error);
    check("BOM comments blanks CRLF and validated disabled records", decoratedSession.isObject() && error.isEmpty()
        && int(decoratedSession["eqTextImport"]["filterRecords"]) == 2 && int(decoratedSession["eqTextImport"]["enabledFilters"]) == 1
        && statesMatch(document, decoratedSession)
        && decoratedSession["eqTextImport"]["sourceText"].toString().toStdString() == decorated);
    const std::string ordered = std::string("Preamp: -7 dB\n")
        + "Filter 1: ON PK Fc 500 Hz Gain -2 dB Q 1\n"
        + "Filter 2: ON LSC Fc 100 Hz Gain 3 dB Q " + shelfQ + "\n"
        + "Filter 3: ON PK Fc 1000 Hz Gain -4 dB Q 2\n"
        + "Filter 4: ON HSC Fc 12000 Hz Gain 2 dB Q " + shelfQ + "\n"
        + "Filter 5: ON PK Fc 2000 Hz Gain 1 dB Q 0.75\n"
        + "Filter 6: OFF PK Fc 3000 Hz Gain 12 dB Q 8\n"
        + "Filter 7: ON PK Fc 5000 Hz Gain -1 dB Q 1.5\n"
        + "Filter 8: ON PK Fc 8000 Hz Gain 2 dB Q 1\n"
        + "Filter 9: ON PK Fc 20000 Hz Gain -3 dB Q 0.5\n";
    const auto orderSession = makeEqTextSession(ordered, "Ordered fixture", error);
    std::array<EqSettings, 4> packed{}; bool orderOk = orderSession.isObject() && error.isEmpty()
        && orderSession["lanes"][0]["slots"].size() == 4;
    for (int i = 0; i < 4; ++i) orderOk = decodeSlot(orderSession, i, packed[std::size_t(i)]) && orderOk;
    check("packing preserves PK before shelf and high-shelf termination and fourth bell", orderOk
        && packed[0].bands[0].gainDb == 0 && packed[0].bands[1].frequencyHz == 500
        && packed[1].bands[0].frequencyHz == 100 && packed[1].bands[1].frequencyHz == 1000 && packed[1].bands[4].frequencyHz == 12000
        && packed[2].bands[1].frequencyHz == 2000 && packed[2].bands[2].frequencyHz == 5000 && packed[2].bands[3].frequencyHz == 8000
        && packed[3].bands[1].frequencyHz == 20000 && packed[3].bands[2].gainDb == 0
        && packed[0].preampDb == -7 && packed[1].preampDb == 0 && packed[2].preampDb == 0 && packed[3].preampDb == 0);
    PluginLibrary library; ProcessGraph restored;
    check("session restores native EQP1 without providers missing", restored.loadSession(orderSession, library).isEmpty() && !restored.hasMissing());
    const auto fresh = restored.session(&error);
    check("native state and original source survive exact session roundtrip", error.isEmpty() && statesMatch(orderSession, fresh)
        && fresh["eqTextImport"]["sourceText"].toString().toStdString() == ordered);
    std::string boundary = "Preamp: -24 dB\n";
    for (int i = 1; i <= 24; ++i) boundary += filter(i);
    const auto eightSlots = makeEqTextSession(boundary, "Eight processors", error);
    check("twenty-four sequential bells exactly fill eight native processors", eightSlots.isObject() && error.isEmpty()
        && int(eightSlots["eqTextImport"]["processorCount"]) == 8);
    boundary += filter(25);
    check("twenty-fifth bell rejects whole input instead of truncation", makeEqTextSession(boundary, "Overflow", error).isVoid() && error.contains("Line 26:") && error.contains("eight"));
    std::string records = oneFilter;
    for (int i = 2; i <= 64; ++i) records += filter(i, "PK", "1", false);
    check("sixty-four validated filter records accepted", makeEqTextSession(records, "Record boundary", error).isObject() && error.isEmpty());
    records += filter(65, "PK", "1", false);
    check("disabled sixty-fifth record still rejects whole input", makeEqTextSession(records, "Records overflow", error).isVoid() && error.contains("64 filter"));
    std::string exactSize = oneFilter; exactSize += "#"; exactSize.append(65536 - exactSize.size(), 'a');
    check("65536 byte source retained exactly", makeEqTextSession(exactSize, "Size boundary", error)["eqTextImport"]["sourceText"].toString().toStdString() == exactSize && error.isEmpty());
    exactSize += "a";
    check("65537 byte source fails atomically", makeEqTextSession(exactSize, "Too large", error).isVoid() && error.isNotEmpty());
    const std::vector<std::string> invalid{
        "", "# comments only\n", "Filter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1\n", "Preamp: 0 dB\n",
        std::string(oneFilter) + "Preamp: -1 dB\n", "Preamp: 1 dB\n" + filter(1), "Preamp: -24.01 dB\n" + filter(1),
        "Preamp: nan dB\n" + filter(1), "Preamp: -7x dB\n" + filter(1), "Preamp: +-7 dB\n" + filter(1),
        "Preamp: -7 dB extra\n" + filter(1), std::string(oneFilter) + "Include: other.txt\n", std::string(oneFilter) + "Channel: L\n",
        std::string(oneFilter) + "GraphicEQ: 100 -3\n", "Preamp: -7 dB\n" + filter(1, "LP"),
        "Preamp: -7 dB\nFilter 0: ON PK Fc 1000 Hz Gain -3 dB Q 1\n",
        "Preamp: -7 dB\nFilter -1: ON PK Fc 1000 Hz Gain -3 dB Q 1\n",
        "Preamp: -7 dB\nFilter 4294967296: ON PK Fc 1000 Hz Gain -3 dB Q 1\n",
        std::string(oneFilter) + filter(1, "PK", "1", false), "Preamp: -7 dB\n" + filter(1, "PK", "1", false),
        "Preamp: -7 dB\nFilter 1: ON PK Fc 19 Hz Gain -3 dB Q 1\n", "Preamp: -7 dB\nFilter 1: ON PK Fc 20001 Hz Gain -3 dB Q 1\n",
        "Preamp: -7 dB\nFilter 1: ON PK Fc 1000 Hz Gain -12.01 dB Q 1\n", "Preamp: -7 dB\nFilter 1: ON PK Fc 1000 Hz Gain 12.01 dB Q 1\n",
        "Preamp: -7 dB\n" + filter(1, "PK", "0.299"), "Preamp: -7 dB\n" + filter(1, "PK", "8.001"),
        "Preamp: -7 dB\n" + filter(1, "PK", "inf"), "Preamp: -7 dB\n" + filter(1, "PK", "1e-9999"),
        "Preamp: -7 dB\nFilter 1: OFF PK Fc 1000 Hz Gain 13 dB Q 1\n" + filter(2),
        "Preamp: -7 dB\n" + filter(1, "LSC", "0.7001"), "Preamp: -7 dB\n" + filter(1, "HSC", "0.7101"),
        "Preamp: -7 dB\n" + filter(1, "HSC", "1.0001", false) + filter(2),
        "Preamp: -7.001 dB\n" + filter(1), "Preamp: -7 dB\nFilter 1: ON PK Fc 1000.5 Hz Gain -3 dB Q 1\n",
        "Preamp: -7 dB\nFilter 1: ON PK Fc 1000 Hz Gain -3.001 dB Q 1\n", "Preamp: -7 dB\n" + filter(1, "PK", "1.0001"),
        "Preamp: -7 dB\nFilter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1 extra\n",
        std::string(oneFilter) + std::string("\0", 1), std::string(oneFilter) + "#\xff\n"
    };
    const auto preserved = juce::JSON::toString(document);
    for (std::size_t i = 0; i < invalid.size(); ++i)
    {
        error = "stale diagnostic";
        // This one former rejection is exactly the new explicit-Channel
        // feature. Keep every other legacy case and its index unchanged.
        if (invalid[i] == std::string(oneFilter) + "Channel: L\n")
        {
            const auto accepted = makeEqTextSession(invalid[i], "Initial ALL", error);
            check("tail Channel directive preserves initial ALL for prior commands", accepted.isObject() && error.isEmpty()
                && int(accepted["eqTextImport"]["version"]) == 3 && bool(accepted["eqTextImport"]["channelAware"])
                && int(accepted["eqTextImport"]["enabledFilters"]) == 1
                && int(accepted["eqTextImport"]["channels"][0]["enabledFilters"]) == 1
                && int(accepted["eqTextImport"]["channels"][1]["enabledFilters"]) == 1
                && double(accepted["eqTextImport"]["channels"][0]["preampDb"]) == -7
                && double(accepted["eqTextImport"]["channels"][1]["preampDb"]) == -7);
            continue;
        }
        const auto rejected = makeEqTextSession(invalid[i], "Rejected", error);
        check("strict invalid text rejects without partial session " + juce::String(int(i)), rejected.isVoid()
            && error.isNotEmpty() && error != "stale diagnostic" && juce::JSON::toString(document) == preserved);
    }
    check("line error identifies off-grid shelf precisely", makeEqTextSession("Preamp: -7 dB\n" + filter(1, "LSC", "0.7001"), "Shelf", error).isVoid()
        && error.contains("Line 2:") && error.contains("sqrt(0.5)"));
    check("exact sqrt-half shelf Q accepted", makeEqTextSession("Preamp: 0 dB\n" + filter(1, "LSC", shelfQ), "Shelf", error).isObject() && error.isEmpty());
    check("explicit plus and scientific numeric form on native grid", makeEqTextSession("Preamp: -7e0 dB\nFilter 1: ON PK Fc +1e3 Hz Gain +3e0 dB Q +1e0\n", "Numbers", error).isObject() && error.isEmpty());
    check("error cleared after earlier rejection", makeEqTextSession(oneFilter, "Again", error).isObject() && error.isEmpty());

    const std::string mixed="Preamp: -6 dB\nFilter 1: ON LSC Fc 100 Hz Gain 3 dB Q 0.7\n"
        "Filter 2: ON PK Fc 1000 Hz Gain -2 dB Q 1.5\nFilter 3: ON HSC Fc 6000 Hz Gain 2 dB Q 0.71\n"
        "Filter 4: ON LSC Fc 300 Hz Gain -3 dB Q 1.25\nFilter 5: ON HSC Fc 12000 Hz Gain 2 dB Q 0.7071067811865476\n"
        "Filter 6: OFF HSC Fc 4000 Hz Gain 8 dB Q 8\n";
    const auto mixedSession=makeEqTextSession(mixed,"Mixed real Q",error);
    const std::array<const char*,6> expectedIds{"parametric-eq","low-q-shelf","parametric-eq","high-q-shelf","low-q-shelf","parametric-eq"};
    bool mixedOrder=mixedSession.isObject() && error.isEmpty() && mixedSession["lanes"][0]["slots"].size()==6;
    for(int i=0;i<6;++i)mixedOrder &= mixedSession["lanes"][0]["slots"][i]["builtin"].toString()==expectedIds[size_t(i)];
    check("real Q shelves retain source order mixed with old S1 shelves and bells",mixedOrder
        && int(mixedSession["eqTextImport"]["enabledFilters"])==5 && int(mixedSession["eqTextImport"]["processorCount"])==6);
    EqSettings front,following;
    check("initial Q shelf preamp occurs once before filters",decodeSlot(mixedSession,0,front) && decodeSlot(mixedSession,2,following)
        && front.preampDb==-6 && following.preampDb==0 && front.bands[0].gainDb==0 && front.bands[1].gainDb==0);
    for(const int index:{1,3,4})
    {
        juce::MemoryBlock bytes;bytes.fromBase64Encoding(mixedSession["lanes"][0]["slots"][index]["state"].toString());QShelfSettings decoded;
        check("mixed source stores actual QSH1 shelf "+juce::String(index),QShelfKernel::decodeState(bytes.getData(),bytes.getSize(),decoded)
            && decoded.high==(index==3) && std::abs(decoded.q-(index==1?.7f:index==3?.71f:1.25f))<1e-6);
    }
    const auto zeroPreamp=makeEqTextSession("Preamp: 0 dB\n"+filter(1,"LSC","0.7"),"No extra preamp",error);
    check("zero preamp before first Q shelf consumes no extra slot",zeroPreamp["lanes"][0]["slots"].size()==1
        && zeroPreamp["lanes"][0]["slots"][0]["builtin"].toString()=="low-q-shelf");
    std::string shelfBoundary="Preamp: 0 dB\n";for(int i=1;i<=8;++i)shelfBoundary+=filter(i,"HSC","0.71");
    check("eight real Q shelves fit without hidden preamp",makeEqTextSession(shelfBoundary,"Q capacity",error)["lanes"][0]["slots"].size()==8 && error.isEmpty());
    check("required preamp counts against eight Q shelf capacity",makeEqTextSession("Preamp: -6 dB\n"+shelfBoundary.substr(shelfBoundary.find('\n')+1),"Q preamp overflow",error).isVoid()
        && error.contains("eight"));
    shelfBoundary+=filter(9,"LSC","0.7");
    check("ninth Q shelf rejects whole file",makeEqTextSession(shelfBoundary,"Q overflow",error).isVoid() && error.contains("eight"));

    double maximumError = 0, maximumRmsError = 0;
    for(const bool realQ:{false,true})
    for (const auto rate : audioSampleRates)
    {
        ProcessGraph graph;
        const auto& qualifiedSession=realQ?mixedSession:orderSession;
        bool valid = graph.loadSession(qualifiedSession, library).isEmpty() && graph.prepare(rate, 127).isEmpty();
        check("imported graph prepares at exact supported rate " + juce::String(rate), valid && graph.pdcLatency == 0);
        if (!valid) continue;
        auto stage0 = unity; stage0[1] = {'P',500,-2,1};
        auto stage1 = unity; stage1[0] = {'L',100,3,std::sqrt(.5)}; stage1[1] = {'P',1000,-4,2}; stage1[4] = {'H',12000,2,std::sqrt(.5)};
        auto stage2 = unity; stage2[1] = {'P',2000,1,.75}; stage2[2] = {'P',5000,-1,1.5}; stage2[3] = {'P',8000,2,1};
        auto stage3 = unity; stage3[1] = {'P',20000,-3,.5};
        std::vector<ReferenceStage> reference;
        if(!realQ){reference.emplace_back(stage0, -7, rate); reference.emplace_back(stage1, 0, rate);
            reference.emplace_back(stage2, 0, rate); reference.emplace_back(stage3, 0, rate);}
        else
        {
            reference.emplace_back(unity,-6,rate);
            auto s=unity;s[0]={'L',100,3,double(.7f)};reference.emplace_back(s,0,rate);
            s=unity;s[1]={'P',1000,-2,1.5};reference.emplace_back(s,0,rate);
            s=unity;s[4]={'H',6000,2,double(.71f)};reference.emplace_back(s,0,rate);
            s=unity;s[0]={'L',300,-3,1.25};reference.emplace_back(s,0,rate);
            s=unity;s[4]={'H',12000,2,std::sqrt(.5)};reference.emplace_back(s,0,rate);
        }
        constexpr int frames = 16001;
        juce::AudioBuffer<float> input(2, frames), output(2, frames);
        for (int i = 0; i < frames; ++i)
        {
            input.setSample(0, i, float(.035 * std::sin(.017 * i + .0000021 * i * i) + (i == 0 ? .1 : 0)));
            input.setSample(1, i, float(.027 * std::cos(.029 * i + .0000037 * i * i) - (i == 31 ? .08 : 0)));
        }
        int position = 0; std::size_t index = 0; const std::array<int, 7> chunks{1,31,127,8192,7,509,17};
        while (position < frames)
        {
            const int count = std::min(chunks[index++ % chunks.size()], frames - position);
            std::array<const float*, 2> in{input.getReadPointer(0, position), input.getReadPointer(1, position)};
            std::array<float*, 2> out{output.getWritePointer(0, position), output.getWritePointer(1, position)};
            graph.process(in.data(), 2, out.data(), 2, count); position += count;
        }
        double peak = 0, square = 0; bool finite = true;
        for (int i = 0; i < frames; ++i) for (std::size_t channel = 0; channel < 2; ++channel)
        {
            float expected = input.getSample(int(channel), i);
            for (auto& stage : reference) expected = stage.tick(channel, expected);
            const double actual = output.getSample(int(channel), i), delta = actual - expected;
            finite = finite && std::isfinite(actual); peak = std::max(peak, std::abs(delta)); square += delta * delta;
        }
        const double rms = std::sqrt(square / (2 * frames));
        maximumError = std::max(maximumError, peak); maximumRmsError = std::max(maximumRmsError, rms);
        check(juce::String(realQ?"mixed real-Q: ":"S1: ")+"actual graph PCM matches independent source-Q cascade including unity bands " + juce::String(rate), finite && peak <= 1e-6 && rms <= 1e-7);
        graph.stop(); const auto captured = graph.session(&error);
        check("prepared six-rate graph retains exact authored states and source " + juce::String(rate), error.isEmpty()
            && statesMatch(qualifiedSession, captured) && captured["eqTextImport"]["sourceText"].toString().toStdString() == (realQ?mixed:ordered));
    }
    {
        constexpr int frames = 4097;
        juce::AudioBuffer<float> input(2, frames), output(2, frames);
        for (int i = 0; i < frames; ++i)
        {
            input.setSample(0, i, float(.08 * std::sin(2 * std::numbers::pi * 1000 * i / 48000.)
                + .02 * std::sin(2 * std::numbers::pi * 6000 * i / 48000.) + (i == 0 ? .1 : 0)));
            input.setSample(1, i, float(.07 * std::cos(2 * std::numbers::pi * 1321 * i / 48000.)
                + .015 * std::sin(2 * std::numbers::pi * 7300 * i / 48000.) - (i == 31 ? .08 : 0)));
        }
        for (const bool leftOnly : {true, false})
        {
            const int selected = leftOnly ? 0 : 1, bypass = 1 - selected;
            const std::string source = std::string("Preamp: 0 dB\nChannel: ") + (leftOnly ? "L\n" : "2\n")
                + "Filter 1: ON PK Fc 1000 Hz Gain -6 dB Q 1\n";
            const auto session = makeEqTextSession(source, "One channel", error);
            juce::var captured;
            const bool ready = session.isObject() && error.isEmpty() && renderChannelSession(session, input, output, captured);
            double difference = 0, referenceError = 0;
            auto settings = unity; settings[1] = {'P',1000,-6,1};
            ReferenceStage reference(settings, 0, 48000);
            if (ready) for (int i = 0; i < frames; ++i)
            {
                difference = std::max(difference, std::abs(double(output.getSample(selected, i)) - input.getSample(selected, i)));
                referenceError = std::max(referenceError, std::abs(double(output.getSample(selected, i))
                    - reference.tick(std::size_t(selected), input.getSample(selected, i))));
            }
            check(juce::String(leftOnly ? "L-only" : "R-only") + " filter changes selected PCM and leaves other channel bit exact",
                ready && difference > .005 && referenceError <= 1e-6
                && std::memcmp(input.getReadPointer(bypass), output.getReadPointer(bypass), sizeof(float) * frames) == 0
                && channelStatesMatch(session, captured));
        }
        const std::string source = "Preamp: -6 dB\nFilter 7: ON PK Fc 700 Hz Gain -1 dB Q 0.8\n"
            "Channel: 1\nPreamp: -0.1 dB\nPreamp: -0.2 dB\n"
            "Filter 1: ON LSC Fc 120 Hz Gain 2 dB Q 0.7\nFilter 1: ON PK Fc 1900 Hz Gain -3 dB Q 1.2\n"
            "Channel: R\nPreamp: -2 dB\nFilter 1: ON HSC Fc 6500 Hz Gain 1.5 dB Q 0.71\n"
            "Channel: L R\nFilter 1: ON PK Fc 5000 Hz Gain -2 dB Q 0.75\n"
            "Channel: all\nPreamp: -1 dB\nFilter 1: OFF PK Fc 1000 Hz Gain 1 dB Q 1\n";
        const auto session = makeEqTextSession(source, "Independent channels", error);
        check("scoped metadata counts source filters once and sums selected preamps on native grid", session.isObject() && error.isEmpty()
            && int(session["schema"]) == 3 && session["lanes"].size() == 2
            && int(session["eqTextImport"]["filterRecords"]) == 6 && int(session["eqTextImport"]["enabledFilters"]) == 5
            && int(session["eqTextImport"]["processorCount"]) == 6
            && !session["eqTextImport"].hasProperty("preampDb")
            && session["eqTextImport"]["channels"][0]["label"].toString() == "L"
            && session["eqTextImport"]["channels"][1]["label"].toString() == "R"
            && int(session["eqTextImport"]["channels"][0]["enabledFilters"]) == 4
            && int(session["eqTextImport"]["channels"][1]["enabledFilters"]) == 3
            && double(session["eqTextImport"]["channels"][0]["preampDb"]) == -7.3
            && double(session["eqTextImport"]["channels"][1]["preampDb"]) == -9
            && session["eqTextImport"]["sourceText"].toString().toStdString() == source);
        std::array<std::vector<ReferenceStage>, 2> reference;
        for (int channel = 0; channel < 2; ++channel)
        {
            auto stage = unity; stage[1] = {'P',700,-1,double(.8f)};
            reference[std::size_t(channel)].emplace_back(stage, channel == 0 ? double(-7.3f) : -9, 48000);
        }
        auto stage = unity; stage[0] = {'L',120,2,double(.7f)};
        reference[0].emplace_back(stage, 0, 48000);
        stage = unity; stage[1] = {'P',1900,-3,double(1.2f)}; stage[2] = {'P',5000,-2,.75};
        reference[0].emplace_back(stage, 0, 48000);
        stage = unity; stage[4] = {'H',6500,1.5,double(.71f)};
        reference[1].emplace_back(stage, 0, 48000);
        stage = unity; stage[1] = {'P',5000,-2,.75}; reference[1].emplace_back(stage, 0, 48000);
        juce::var captured;
        const bool ready = session.isObject() && renderChannelSession(session, input, output, captured);
        double peak = 0, square = 0;
        if (ready) for (int i = 0; i < frames; ++i) for (int channel = 0; channel < 2; ++channel)
        {
            float expected = input.getSample(channel, i);
            for (auto& section : reference[std::size_t(channel)]) expected = section.tick(std::size_t(channel), expected);
            const double delta = output.getSample(channel, i) - expected;
            peak = std::max(peak, std::abs(delta)); square += delta * delta;
        }
        check("mixed initial ALL L R lists and repeated labels match independent ordered channel cascades",
            ready && peak <= 1e-6 && std::sqrt(square / (2 * frames)) <= 1e-7 && channelStatesMatch(session, captured));
        const auto reopened = juce::JSON::parse(juce::JSON::toString(captured));
        juce::AudioBuffer<float> repeated(2, frames); juce::var recaptured;
        const bool reloaded = ready && renderChannelSession(reopened, input, repeated, recaptured, false);
        check("explicit stereo graph JSON reload keeps native states routing and partition-independent PCM", reloaded
            && channelStatesMatch(session, recaptured)
            && std::memcmp(output.getReadPointer(0), repeated.getReadPointer(0), sizeof(float) * frames) == 0
            && std::memcmp(output.getReadPointer(1), repeated.getReadPointer(1), sizeof(float) * frames) == 0);
        const auto gainOnly = makeEqTextSession("Channel: L\nPreamp: -3 dB\nChannel: R\n" + filter(1), "Gain only channel", error);
        check("channel with attenuation but no filters retains native preamp instead of bypassing it", gainOnly.isObject() && error.isEmpty()
            && gainOnly["lanes"][0]["slots"].size() == 1
            && int(gainOnly["eqTextImport"]["channels"][0]["enabledFilters"]) == 0
            && double(gainOnly["eqTextImport"]["channels"][0]["preampDb"]) == -3);
        std::string capacity = "Preamp: 0 dB\nChannel: L\n";
        for (int i = 0; i < 8; ++i) capacity += filter(1, "HSC", "0.71");
        capacity += "Channel: R\n";
        for (int i = 0; i < 8; ++i) capacity += filter(1, "HSC", "0.71");
        const auto full = makeEqTextSession(capacity, "Eight each", error);
        check("explicit channels each admit eight real-Q shelves without source-count duplication", full.isObject() && error.isEmpty()
            && int(full["eqTextImport"]["processorCount"]) == 16 && int(full["eqTextImport"]["enabledFilters"]) == 16);
        check("ninth selected-channel slot rejects whole stereo import", makeEqTextSession(capacity + filter(1), "Too many", error).isVoid()
            && error.contains("eight"));
        const std::array<const char*, 8> badScopes{"", "LFE", "3", "L R C", "ALL L", "L,R", "all R", "left"};
        bool rejected = true;
        for (const auto* scope : badScopes)
            rejected &= makeEqTextSession(std::string(oneFilter) + "Channel: " + scope + "\n", "Unknown scope", error).isVoid() && error.isNotEmpty();
        check("unknown empty multichannel and mixed ALL scopes reject without partial session", rejected);
        check("scoped sum cannot exceed native preamp range", makeEqTextSession("Preamp: -24 dB\nChannel: R\nPreamp: -0.01 dB\n" + filter(1), "Too quiet", error).isVoid()
            && error.contains("Summed Preamp"));
        check("explicit Channel still requires a preamp and validates disabled filters", makeEqTextSession("Channel: L\n" + filter(1), "No preamp", error).isVoid()
            && makeEqTextSession("Channel: R\nPreamp: 0 dB\nFilter 1: OFF PK Fc 1000 Hz Gain 13 dB Q 1\n" + filter(1), "Invalid disabled", error).isVoid());
        std::string scopedRecords = "Channel: ALL\n" + std::string(oneFilter);
        for (int i = 1; i < 64; ++i) scopedRecords += filter(1, "PK", "1", false);
        check("scoped mode retains sixty-four-record bound despite ignored labels", makeEqTextSession(scopedRecords, "64 records", error).isObject() && error.isEmpty()
            && makeEqTextSession(scopedRecords + filter(1, "PK", "1", false), "65 records", error).isVoid());
    }
    {
        const std::string text = "Channel: L\nPreamp: -6 dB\nFilter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1\n"
            "Channel: R\nPreamp: -9 dB\nFilter 1: ON PK Fc 3500 Hz Gain -2 dB Q 0.75\n";
        PluginLibrary library; auto graph = insertionFixture(library, true);
        check("EQ insertion fixture retains configured colour IR and parallel paths", bool(graph));
        if (graph)
        {
            const auto before = graph->session(); const auto identities = insertionIdentities(*graph);
            const auto oldRoutes = graph->routingConnections(); const auto oldEndpoints = graph->routingEndpoints();
            const auto anchor = graph->lanes[0]->instanceId;
            const auto insertion = insertEqTextAt(*graph, anchor, text, "My stereo correction", 96000, 254);
            const auto after = graph->session(); auto expected = before.clone();
            expected.getDynamicObject()->setProperty("routing", after["routing"].clone());
            if (after["lanes"].size() == 4) for (int lane = 2; lane < 4; ++lane) expected["lanes"].getArray()->add(after["lanes"][lane].clone());
            const auto currentIdentities = insertionIdentities(*graph);
            check("append preserves existing lane slot processor addresses and exact tuning root source protection presentation metadata",
                insertion.isEmpty() && after["lanes"].size() == 4 && identities.size() <= currentIdentities.size()
                && std::equal(identities.begin(), identities.end(), currentIdentities.begin())
                && juce::JSON::toString(expected) == juce::JSON::toString(after) && graph->getOversamplingFactor() == 2);
            bool retained = insertion.isEmpty(), fresh = retained;
            const auto routes = graph->routingConnections();
            for (const auto& edge : oldRoutes) if (edge.destination != anchor)
                retained = retained && std::find(routes.begin(), routes.end(), edge) != routes.end();
            int incoming = 0; for (const auto& edge : routes) if (edge.destination == anchor) { ++incoming; retained = retained && edge.inputPort == 3 && edge.sourceChannel == edge.destinationChannel; }
            juce::StringArray seen; for (const auto& endpoint : oldEndpoints) seen.add(endpoint.id);
            for (std::size_t lane = 2; lane < graph->lanes.size(); ++lane)
            {
                const auto acceptId = [&](const juce::String& id) { if (seen.contains(id)) return false; seen.add(id); return true; };
                fresh = fresh && acceptId(graph->lanes[lane]->instanceId)
                    && graph->lanes[lane]->sessionRecord["eqTextImport"]["sourceText"].toString().toStdString() == text;
                for (const auto& slot : graph->lanes[lane]->slots)
                {
                    const auto* eq = dynamic_cast<const ParametricEqProcessor*>(slot->processor.get());
                    fresh = fresh && acceptId(slot->instanceId) && eq && !eq->isPrepared();
                }
            }
            check("only the unique stereo pair is replaced with fresh released nodes and original port retained", retained && incoming == 2 && fresh);
            const auto countMix = [](const auto& edges) { return std::count_if(edges.begin(), edges.end(), [](const auto& edge) { return edge.destination == "MIX"; }); };
            const auto beforeLegacy = graph->routingConnections(); const auto priorIds = graph->routingEndpoints();
            const auto legacy = insertEqTextAt(*graph, "OUTPUT", oneFilter, "Common EQ", 96000, 254);
            bool legacyFresh = legacy.isEmpty();
            if (legacyFresh) for (const auto& old : priorIds)
            {
                legacyFresh = legacyFresh && graph->lanes.back()->instanceId != old.id;
                for (const auto& slot : graph->lanes.back()->slots) legacyFresh = legacyFresh && slot->instanceId != old.id;
            }
            check("legacy common EQ adds one lane without an unintended shared MIX bypass feed",
                legacyFresh && graph->lanes.size() == 5 && countMix(beforeLegacy) == countMix(graph->routingConnections()));
        }
        auto multipleInputs = insertionFixture(library, false);
        if (multipleInputs)
        {
            const auto anchor = multipleInputs->lanes[0]->instanceId;
            auto routes = multipleInputs->routingConnections();
            const std::array<ProcessGraph::RouteConnection, 2> unaffected{{
                {"INPUT", 0, anchor, 0, 1}, {"INPUT", 1, anchor, 1, 1}}};
            routes.insert(routes.end(), unaffected.begin(), unaffected.end());
            const auto ready = multipleInputs->setRoutingConnections(routes).isEmpty();
            const auto phase = GraphicEqDesign::PhaseMode::minimumPhase;
            const auto inserted = insertEqTextAt(*multipleInputs, anchor, text, "Selected input", 48000, 127, phase, 3);
            const auto edited = multipleInputs->routingConnections();
            bool exact = ready && inserted.isEmpty();
            for (const auto& edge : routes)
                exact &= (std::find(edited.begin(), edited.end(), edge) != edited.end())
                    == (edge.destination != anchor || edge.inputPort != 3);
            const auto newInput = [&](int channel)
            {
                return std::any_of(edited.begin(), edited.end(), [&](const auto& edge)
                { return edge.destination == anchor && edge.inputPort == 3 && edge.sourceChannel == channel
                        && edge.destinationChannel == channel; });
            };
            check("importing stereo EQ at one occupied input preserves all other mixer feeds", exact && newInput(0) && newInput(1));
        }
        auto linear = insertionFixture(library, false);
        if (linear)
        {
            const auto inserted = insertEqTextAt(*linear, linear->lanes[0]->instanceId, text, "Stereo room EQ", 48000, 127);
            const auto saved = linear->session(); auto reloaded = std::make_unique<ProcessGraph>();
            const bool loaded = reloaded->loadSession(juce::JSON::parse(juce::JSON::toString(saved)), library).isEmpty();
            const bool prepared = inserted.isEmpty() && loaded && linear->prepare(48000,127).isEmpty() && reloaded->prepare(48000,127).isEmpty();
            double peak = 0, square = 0; bool finite = prepared;
            if (prepared)
            {
                constexpr int frames = 2049; juce::AudioBuffer<float> input(2,frames), output, recalled;
                for (int n=0;n<frames;++n) { input.setSample(0,n,float(.04*std::sin(.031*n)+(n==0?.1:0))); input.setSample(1,n,float(.05*std::cos(.117*n)-(n==17?.07:0))); }
                renderInsertionGraph(*linear,input,output); renderInsertionGraph(*reloaded,input,recalled);
                auto leftBands=unity,rightBands=unity; leftBands[1]={'P',1000,-3,1}; rightBands[1]={'P',3500,-2,.75};
                ReferenceStage left(leftBands,-6,48000),right(rightBands,-9,48000);
                const float dryGain=juce::Decibels::decibelsToGain(-12.f),masterGain=juce::Decibels::decibelsToGain(-6.f);
                const auto sample=[&](int channel,int n){return n>=0?input.getSample(channel,n):0.f;};
                for(int n=0;n<frames;++n)
                {
                    const int t=n-256;
                    const float roomL=t<0?0.f:float(.75*sample(0,t)+.125*sample(1,t-2));
                    const float roomR=t<0?0.f:float(-.0625*sample(0,t-1)+.5*sample(1,t));
                    const std::array<float,2> wet{left.tick(0,roomL),right.tick(1,roomR)};
                    for(int channel=0;channel<2;++channel)
                    {
                        const float expected=(wet[std::size_t(channel)]+(t<0?0.f:sample(channel,t)*dryGain))*masterGain;
                        const double delta=double(output.getSample(channel,n))-expected;
                        finite=finite&&std::isfinite(delta)&&std::isfinite(recalled.getSample(channel,n));
                        peak=std::max(peak,std::abs(delta)); square+=delta*delta;
                    }
                }
                check("appended L R EQ after cross-channel IR preserves independent parallel feed and matches DF1 plus direct convolution",
                    finite&&linear->pdcLatency==256&&peak<=1e-6&&std::sqrt(square/(2*frames))<=1e-7);
                check("appended graph save reload preserves native states and complete PCM",
                    finite&&std::memcmp(output.getReadPointer(0),recalled.getReadPointer(0),sizeof(float)*frames)==0
                    &&std::memcmp(output.getReadPointer(1),recalled.getReadPointer(1),sizeof(float)*frames)==0);
                linear->stop(); reloaded->stop();
            }
            else check("appended IR parallel graph prepares for acoustic transfer check",false);
        }
        else check("linear IR insertion fixture constructs",false);
        auto rejected=insertionFixture(library,false);
        if(rejected)
        {
            const auto unchanged=[&](const juce::String& anchor,std::string_view source,double rate,int block)
            {
                const auto before=juce::JSON::toString(rejected->session()); const auto identities=insertionIdentities(*rejected);
                const auto error=insertEqTextAt(*rejected,anchor,source,"Rejected",rate,block);
                return error.isNotEmpty()&&before==juce::JSON::toString(rejected->session())&&identities==insertionIdentities(*rejected);
            };
            const auto anchor=rejected->lanes[0]->instanceId;
            check("bad text unknown point and invalid internal geometry preserve exact old document and objects",
                unchanged(anchor,"Channel: LFE\n",48000,127)&&unchanged("missing",text,48000,127)
                &&unchanged(anchor,text,0,127)&&unchanged(anchor,text,48000,0));
            auto routes=rejected->routingConnections(); routes.push_back({"INPUT",0,anchor,0,4});
            const bool wired=rejected->setRoutingConnections(routes).isEmpty();
            check("multiple input ports refuse ambiguous insertion without editing any branch",wired&&unchanged(anchor,text,48000,127));
            rejected->setRoutingConnections(std::vector<ProcessGraph::RouteConnection>(routes.begin(),routes.end()-1));
            const bool prepared=rejected->prepare(48000,127).isEmpty();
            check("prepared but non-running graph refuses insertion without stopping old processors",prepared&&unchanged(anchor,text,48000,127));
            rejected->stop(); while(rejected->lanes.size()<std::size_t(ProcessGraph::maxLanes))rejected->addLane();
            check("full graph refuses complete EQ fragment rather than partially appending lanes",unchanged(anchor,text,48000,127));
        }
        else check("rejection fixture constructs",false);
    }
    auto* result = new juce::DynamicObject(); result->setProperty("count", cases.size()); result->setProperty("failed", failed);
    result->setProperty("cases", juce::var(cases)); result->setProperty("maximumError", maximumError); result->setProperty("rmsError", maximumRmsError);
    result->setProperty("claimLimit", "Strict text subset, native provider/state/graph PCM only; effective Fc follows native 0.45*Fs cap. No general AutoEq compatibility, source APO runtime comparison, device, APO installation or calibration qualification.");
    return juce::var(result);
}
}
