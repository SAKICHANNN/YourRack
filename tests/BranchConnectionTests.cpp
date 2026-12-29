#include "BranchConnectionTests.h"
#include "audio/PluginLibrary.h"
#include <algorithm>
#include <cmath>

namespace aura
{
namespace
{
struct Rendered
{
    std::array<float, 2> last{};
    float peak = 0;
    bool finite = true;
};
Rendered render(ProcessGraph& graph, int count = 2048)
{
    std::array<float, 256> left, right, outLeft{}, outRight{};
    left.fill(.1f); right.fill(-.075f);
    const float* input[]{left.data(), right.data()};
    float* output[]{outLeft.data(), outRight.data()};
    Rendered result;
    for (int at = 0, callback = 0; at < count; ++callback)
    {
        // Exercise partial callbacks as well as ordinary stereo blocks.
        const int n = std::min(callback % 2 ? 73 : 256, count - at);
        graph.process(input, 2, output, 2, n);
        for (int c = 0; c < 2; ++c) for (int i = 0; i < n; ++i)
        {
            const float sample = output[c][i];
            result.finite &= std::isfinite(sample);
            result.peak = std::max(result.peak, std::abs(sample));
        }
        result.last = {outLeft[size_t(n - 1)], outRight[size_t(n - 1)]};
        at += n;
    }
    return result;
}
bool near(const Rendered& value, float left, float right)
{
    return value.finite && std::abs(value.last[0] - left) < 2e-6f
        && std::abs(value.last[1] - right) < 2e-6f;
}
class DelayProbe final : public EffectBase
{
public:
    DelayProbe() { setLatencySamples(17); }
    const juce::String getName() const override { return "Branch connection delay probe"; }
    void prepareToPlay(double, int) override { for (auto& channel : history) channel.fill(0); position = 0; }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        frames += uint64_t(buffer.getNumSamples());
        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            for (int c = 0; c < 2; ++c)
            {
                const float input = buffer.getSample(c, i);
                buffer.setSample(c, i, history[size_t(c)][position] * 2);
                history[size_t(c)][position] = input;
            }
            position = (position + 1) % 17;
        }
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    uint64_t frames = 0;
private:
    std::array<std::array<float, 17>, 2> history{};
    size_t position = 0;
};
ProcessGraph::RestoreRequirements requirements(const ProcessGraph& graph)
{
    ProcessGraph::RestoreRequirements result;
    for (const auto& lane : graph.lanes)
    {
        std::vector<bool> slots;
        for (const auto& slot : lane->slots) slots.push_back(bool(slot->processor));
        result.lanes.push_back(std::move(slots));
    }
    for (const auto& slot : graph.master.slots) result.master.push_back(bool(slot->processor));
    return result;
}
}

juce::var runBranchConnectionTests()
{
    juce::Array<juce::var> cases, observations; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* entry = new juce::DynamicObject(); entry->setProperty("name", name); entry->setProperty("passed", passed);
        cases.add(juce::var(entry)); failed += !passed;
    };
    const auto observe = [&](const juce::String& name, const Rendered& pcm)
    {
        auto* entry = new juce::DynamicObject(); entry->setProperty("name", name);
        entry->setProperty("left", pcm.last[0]); entry->setProperty("right", pcm.last[1]);
        entry->setProperty("peak", pcm.peak); entry->setProperty("finite", pcm.finite);
        observations.add(juce::var(entry));
    };
    PluginLibrary library;
    {
        ProcessGraph graph; graph.protection = false;
        auto slot = std::make_unique<Slot>(); auto probe = std::make_unique<DelayProbe>(); auto* processor = probe.get();
        slot->processor = std::move(probe); auto* insert = slot.get(); graph.lanes[0]->slots.push_back(std::move(slot));
        graph.lanes[0]->gainDb = -6; graph.lanes[0]->pan = .25f;
        check("new branch OUTPUT starts connected independently of mute", graph.lanes[0]->outputConnected && !graph.lanes[0]->mute);
        check("stopped setter rejects invalid index", !graph.setLaneOutputConnected(1, false));
        check("stopped setter disconnects without changing gain pan mute solo or bypass", graph.setLaneOutputConnected(0, false)
            && graph.lanes[0]->gainDb == -6 && graph.lanes[0]->pan == .25f && !graph.lanes[0]->mute
            && !graph.lanes[0]->solo && !insert->bypass);
        check("disconnected branch still prepares latency and input history", graph.prepare(48000, 256).isEmpty()
            && graph.pdcLatency == 17 && graph.lanes[0]->latency == 17 && graph.preparedInputHistory().warmupCoverageSamples == 17);
        const auto silent = render(graph);
        observe("disconnected only branch", silent);
        check("disconnected only branch produces exactly zero stereo PCM while processing every frame", silent.finite && silent.peak == 0
            && processor->frames == 2048 && graph.lanes[0]->peak > 0 && !insert->bypass);
        check("prepared setter rejects edits without changing connection", !graph.setLaneOutputConnected(0, true) && !graph.lanes[0]->outputConnected);
        graph.running = true;
        check("running setter rejects edits without changing connection", !graph.setLaneOutputConnected(0, true) && !graph.lanes[0]->outputConnected);
        graph.running = false; graph.release();
        graph.addLane(); graph.lanes[1]->gainDb = -12; graph.lanes[1]->pan = -.2f;
        check("disconnected lane remains in full parallel PDC geometry", graph.prepare(48000, 256).isEmpty()
            && graph.pdcLatency == 17 && graph.lanes[1]->compensation.length == 17);
        const float first = juce::Decibels::decibelsToGain(-6.0f), second = juce::Decibels::decibelsToGain(-12.0f);
        const auto other = render(graph);
        observe("connected other branch", other);
        check("other connected branch contributes its actual gain and stereo balance", near(other, .1f * second, -.075f * second * .8f));
        const auto frames = processor->frames;
        graph.noteControlChange(); graph.lanes[0]->outputConnected = true;
        const auto both = render(graph, 1);
        observe("first frame after reconnect", both);
        check("reconnect uses preserved warm delay and original gain on first sample", near(both, .1f * second + .2f * first * .75f,
            -.075f * second * .8f - .15f * first) && processor->frames == frames + 1 && !insert->bypass);
        graph.noteControlChange(); graph.lanes[0]->outputConnected = false;
        const auto unplug = render(graph, 1);
        observe("first frame after disconnect", unplug);
        check("disconnect immediately removes only its sum contribution without a gain fade", near(unplug, .1f * second, -.075f * second * .8f));
        graph.noteControlChange(); graph.lanes[0]->mute = true; render(graph);
        graph.noteControlChange(); graph.lanes[0]->outputConnected = true;
        check("reconnecting muted branch preserves mute and other branch PCM", near(render(graph, 1), .1f * second, -.075f * second * .8f) && graph.lanes[0]->mute);
        graph.noteControlChange(); graph.lanes[0]->outputConnected = false; graph.lanes[0]->mute = false;
        check("unmuting disconnected branch leaves its output disconnected", near(render(graph), .1f * second, -.075f * second * .8f) && !graph.lanes[0]->outputConnected);
        graph.noteControlChange(); graph.lanes[0]->solo = true; render(graph);
        check("disconnected solo branch retains existing solo selection and produces silence", render(graph).peak == 0
            && graph.lanes[0]->solo && !graph.lanes[0]->outputConnected);
        graph.noteControlChange(); graph.lanes[0]->solo = false; graph.master.outputConnected = false;
        check("MASTER output is fixed connected and ignores branch flag", near(render(graph), .1f * second, -.075f * second * .8f));
        graph.stop();
    }
    {
        ProcessGraph source; source.protection = false; source.lanes[0]->name = "Detached";
        auto slot = library.builtin("Trim"); *dynamic_cast<Builtin*>(slot->processor.get())->amount = -8;
        source.lanes[0]->slots.push_back(std::move(slot)); source.lanes[0]->gainDb = -3;
        source.setLaneOutputConnected(0, false); source.addLane(); source.lanes[1]->name = "Connected"; source.lanes[1]->gainDb = -12;
        juce::String error; auto document = source.session(&error);
        document.getDynamicObject()->setProperty("futureRoot", "root-preserved");
        document["lanes"][0].getDynamicObject()->setProperty("futureLane", "lane-preserved");
        document["lanes"][0]["slots"][0].getDynamicObject()->setProperty("futureSlot", "slot-preserved");
        // A same-name MASTER extension belongs to another producer and must stay opaque.
        auto* masterExtension = new juce::DynamicObject(); masterExtension->setProperty("future", "master-preserved");
        document["master"].getDynamicObject()->setProperty("outputConnected", juce::var(masterExtension));
        const auto opaqueState = document["lanes"][0]["slots"][0]["state"].toString();
        ProcessGraph recalled; const auto load = recalled.loadSession(juce::JSON::parse(juce::JSON::toString(document)), library);
        auto saved = recalled.session(&error);
        check("saved false and true connections survive serialized JSON round trip", load.isEmpty() && error.isEmpty()
            && !recalled.lanes[0]->outputConnected && recalled.lanes[1]->outputConnected
            && saved["lanes"][0]["outputConnected"].isBool() && !bool(saved["lanes"][0]["outputConnected"])
            && bool(saved["lanes"][1]["outputConnected"]));
        check("connection serialization preserves opaque plugin state and unknown node records", saved["futureRoot"].toString() == "root-preserved"
            && saved["lanes"][0]["futureLane"].toString() == "lane-preserved"
            && saved["lanes"][0]["slots"][0]["futureSlot"].toString() == "slot-preserved"
            && saved["lanes"][0]["slots"][0]["state"].toString() == opaqueState
            && saved["master"]["outputConnected"]["future"].toString() == "master-preserved" && recalled.master.outputConnected);
        check("reloaded disconnected branch excludes its real plugin gain from PCM", recalled.prepare(48000, 256).isEmpty()
            && near(render(recalled), .1f * juce::Decibels::decibelsToGain(-12.0f), -.075f * juce::Decibels::decibelsToGain(-12.0f)));
        recalled.release();
        check("saved disconnected branch reconnects with restored plugin and branch gains", recalled.setLaneOutputConnected(0, true)
            && recalled.prepare(48000, 256).isEmpty() && near(render(recalled),
                .1f * (juce::Decibels::decibelsToGain(-12.0f) + juce::Decibels::decibelsToGain(-11.0f)),
                -.075f * (juce::Decibels::decibelsToGain(-12.0f) + juce::Decibels::decibelsToGain(-11.0f))));
        recalled.release(); recalled.setLaneOutputConnected(0, false);
        check("duplicate retains disconnected cable and independent plugin state", recalled.duplicateLane(0, library).isEmpty()
            && !recalled.lanes.back()->outputConnected && recalled.lanes.back()->mute && !recalled.lanes.back()->solo
            && recalled.lanes.back()->slots[0]->processor.get() != recalled.lanes[0]->slots[0]->processor.get()
            && recalled.session()["lanes"][2]["slots"][0]["state"].toString() == opaqueState);
        std::swap(recalled.lanes[0], recalled.lanes[1]);
        check("connection record follows branch reordering", recalled.lanes[0]->name == "Connected" && recalled.lanes[0]->outputConnected
            && recalled.lanes[1]->name == "Detached" && !recalled.lanes[1]->outputConnected
            && recalled.session()["lanes"][1]["futureLane"].toString() == "lane-preserved");
        const auto undo = recalled.session(); const auto required = requirements(recalled);
        recalled.setLaneOutputConnected(1, true);
        check("existing undo snapshot restoration restores saved connection", recalled.restoreSession(undo, library, required).isEmpty()
            && !recalled.lanes[1]->outputConnected && recalled.session()["lanes"][1]["slots"][0]["state"].toString() == opaqueState);
        const auto prior = juce::JSON::toString(recalled.session(), true);
        juce::Array<juce::var> wrong{juce::var(), juce::var(0), juce::var(1.0), juce::var("false"), juce::var(juce::Array<juce::var>{}), juce::var(new juce::DynamicObject())};
        for (int n = 0; n < wrong.size(); ++n)
        {
            auto malformed = undo.clone(); malformed["lanes"][1].getDynamicObject()->setProperty("outputConnected", wrong[n]);
            check("malformed optional connection type rejects atomically " + juce::String(n), recalled.loadSession(malformed, library) == "Invalid branch output connection."
                && juce::JSON::toString(recalled.session(), true) == prior);
        }
        auto masterFalse = document.clone(); masterFalse["master"].getDynamicObject()->setProperty("outputConnected", false);
        check("MASTER false metadata remains opaque and fixed connection remains true", recalled.loadSession(masterFalse, library).isEmpty()
            && recalled.master.outputConnected && !bool(recalled.session()["master"]["outputConnected"]));
        auto legacy = document.clone();
        for (auto& lane : *legacy["lanes"].getArray()) lane.getDynamicObject()->removeProperty("outputConnected");
        check("schema2 missing optional connection defaults every branch connected", recalled.loadSession(legacy, library).isEmpty()
            && recalled.lanes[0]->outputConnected && recalled.lanes[1]->outputConnected);
        legacy.getDynamicObject()->setProperty("schema", 1);
        for (auto& lane : *legacy["lanes"].getArray()) for (auto& insert : *lane["slots"].getArray())
        { insert.getDynamicObject()->removeProperty("identity"); insert.getDynamicObject()->removeProperty("locator"); }
        check("schema1 migration defaults legacy connections and emits schema2 bools", recalled.loadSession(legacy, library).isEmpty()
            && recalled.lanes[0]->outputConnected && recalled.lanes[1]->outputConnected
            && int(recalled.session()["schema"]) == 2 && bool(recalled.session()["lanes"][0]["outputConnected"]));
        legacy["lanes"][0].getDynamicObject()->setProperty("outputConnected", false);
        check("schema1 migration preserves explicit disconnected connection", recalled.loadSession(legacy, library).isEmpty()
            && !recalled.lanes[0]->outputConnected && !bool(recalled.session()["lanes"][0]["outputConnected"]));
        ProcessGraph plain;
        check("new MASTER serialization adds no branch connection property", !plain.session()["master"].getDynamicObject()->hasProperty("outputConnected"));
        auto unavailable = document.clone(); auto missingInsert = unavailable["lanes"][0]["slots"][0];
        missingInsert.getDynamicObject()->setProperty("builtin", "future-connection-probe");
        missingInsert["identity"].getDynamicObject()->setProperty("value", "future-connection-probe");
        const std::array<unsigned char, 7> bytes{0, 255, 83, 0, 17, 254, 129};
        const auto missingState = juce::MemoryBlock(bytes.data(), bytes.size()).toBase64Encoding();
        missingInsert.getDynamicObject()->setProperty("state", missingState);
        ProcessGraph missing;
        check("missing opaque plugin state survives disconnected connection save and clone", missing.loadSession(unavailable, library).isEmpty()
            && missing.hasMissing() && !missing.lanes[0]->outputConnected
            && missing.session()["lanes"][0]["slots"][0]["state"].toString() == missingState
            && missing.duplicateLane(0, library).isEmpty() && !missing.lanes.back()->outputConnected
            && !missing.lanes.back()->slots[0]->processor
            && missing.session()["lanes"][2]["slots"][0]["state"].toString() == missingState
            && missing.session()["lanes"][2]["slots"][0]["futureSlot"].toString() == "slot-preserved");
    }
    {
        ProcessGraph graph; graph.protection = false; graph.lanes[0]->gainDb = 6;
        check("RMS fixture prepares", graph.prepare(48000, 256).isEmpty()); graph.running = true;
        check("RMS capture begins for real in-process PCM", graph.requestRmsMatch());
        render(graph, 72192); ProcessGraph::RmsMatch result;
        check("connected branch RMS comparison completes and applies", graph.readRmsMatch(result)
            && result.issue == ProcessGraph::RmsMatchIssue::none && graph.applyRmsMatch() && graph.rmsMatchWetTrimDb() < -5.99f);
        graph.master.outputConnected = false;
        check("unused MASTER flag does not invalidate RMS control snapshot", graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::none);
        graph.lanes[0]->outputConnected = false; // Exercise existing public-atomic owner convention.
        check("public branch connection change invalidates completed RMS before next callback", graph.readRmsMatch(result)
            && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph.applyRmsMatch());
        render(graph, 1);
        check("callback snapshot invalidates applied RMS trim for direct atomic edit", graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0);
        graph.resetRmsMatch();
        check("disconnected branch permits new RMS request", graph.requestRmsMatch());
        graph.noteControlChange(); graph.lanes[0]->outputConnected = true; graph.noteControlChange(); graph.lanes[0]->outputConnected = false;
        render(graph, 1);
        check("noted connection ABA invalidates pending RMS capture", graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed);
        graph.stop();
    }
    auto* report = new juce::DynamicObject(); report->setProperty("count", cases.size()); report->setProperty("failed", failed);
    report->setProperty("cases", juce::var(cases));
    report->setProperty("observations", juce::var(observations));
    report->setProperty("claimLimit", "Stereo branch OUTPUT sum gating, state preservation and session compatibility using device-independent PCM; no live route, audio stream, arbitrary graph or hardware qualification.");
    return juce::var(report);
}
}
