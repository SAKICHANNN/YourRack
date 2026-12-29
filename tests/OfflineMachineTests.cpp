#include "audio/PluginLibrary.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace aura
{
namespace
{
using Pcm = std::array<std::vector<float>, 2>;
using Route = ProcessGraph::RouteConnection;
constexpr const char* feature = "offline-machine-exclusion-v1";
std::unique_ptr<Slot> unavailable(bool sidechain = false)
{
    auto slot = std::make_unique<Slot>();
    slot->description.name = "Offline machine test provider";
    slot->description.pluginFormatName = "CLAP";
    slot->description.fileOrIdentifier = "offline-machine-missing.clap";
    slot->description.numInputChannels = slot->description.numOutputChannels = 2;
    slot->identity = session::identity("CLAP", "clap-id", "org.aura.offline-machine-test");
    slot->locator = session::locator("unavailable-test-platform", slot->description.fileOrIdentifier, "");
    const uint8_t bytes[]{0, 5, 255, 17, 64, 0, 3};
    slot->missingState.replaceAll(bytes, sizeof(bytes));
    slot->externalSidechain = sidechain;
    slot->error = "Synthetic unavailable provider; retained opaque state.";
    return slot;
}
void pair(std::vector<Route>& routes, const juce::String& from, const juce::String& to, int port = 0)
{ for (int ch = 0; ch < 2; ++ch) routes.push_back({from, ch, to, ch, port}); }
bool declared(const juce::var& document)
{ const auto* list = document["requiredFeatures"].getArray(); return list && list->contains(juce::var(feature)); }
juce::String bytes(const juce::var& value) { return juce::JSON::toString(value, true); }
Pcm programme(int count = 137)
{
    Pcm result{std::vector<float>(size_t(count)), std::vector<float>(size_t(count))};
    for (int i = 0; i < count; ++i)
    {
        result[0][size_t(i)] = i % 7 == 0 ? .125f : float((i % 13) - 6) / 128;
        result[1][size_t(i)] = i % 11 == 0 ? -.25f : float((i % 9) - 4) / 64;
    }
    return result;
}
Pcm render(ProcessGraph& graph, const Pcm& input)
{
    Pcm output{std::vector<float>(input[0].size()), std::vector<float>(input[1].size())};
    constexpr int sizes[]{1, 17, 64, 3, 31};
    size_t at = 0, callback = 0;
    while (at < input[0].size())
    {
        const auto n = int(std::min(size_t(sizes[callback++ % 5]), input[0].size() - at));
        const float* in[]{input[0].data() + at, input[1].data() + at};
        float* out[]{output[0].data() + at, output[1].data() + at};
        graph.process(in, 2, out, 2, n); at += size_t(n);
    }
    return output;
}
bool matches(const Pcm& actual, const Pcm& input, float gain = 1, int delay = 0, float tolerance = 0)
{
    for (int ch = 0; ch < 2; ++ch) for (size_t i = 0; i < actual[ch].size(); ++i)
    {
        const auto expected = i < size_t(delay) ? 0 : input[ch][i - size_t(delay)] * gain;
        if (!std::isfinite(actual[ch][i]) || std::abs(actual[ch][i] - expected) > tolerance) return false;
    }
    return true;
}
class DelayProbe final : public EffectBase
{
public:
    explicit DelayProbe(int frames) : length(frames) { setLatencySamples(frames); }
    const juce::String getName() const override { return "Offline exclusion delay probe"; }
    void prepareToPlay(double, int) override { delay.prepare(length); calls = 0; }
    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override
    { ++calls; delay.process(audio, audio.getNumSamples()); }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    int calls = 0;
private:
    int length; Delay delay;
};
DelayProbe* addDelay(ProcessGraph& graph, PluginLibrary& library, int lane, int frames)
{
    auto slot = library.builtin("Trim"); auto processor = std::make_unique<DelayProbe>(frames);
    auto* result = processor.get(); slot->processor = std::move(processor);
    (lane < 0 ? graph.master : *graph.lanes[size_t(lane)]).slots.push_back(std::move(slot)); return result;
}
// Controlled host-layout probe, with no provider binary or device. The key is
// deliberately ignored by its DSP, but normal sidechain PDC must still align it.
class SidechainPass final : public juce::AudioProcessor
{
public:
    SidechainPass() : AudioProcessor(BusesProperties()
        .withInput("Main", juce::AudioChannelSet::stereo(), true)
        .withInput("Key", juce::AudioChannelSet::stereo(), true)
        .withOutput("Main", juce::AudioChannelSet::stereo(), true)) {}
    bool isBusesLayoutSupported(const BusesLayout& layout) const override
    { return layout.inputBuses.size() == 2 && layout.outputBuses.size() == 1
        && layout.inputBuses[0] == juce::AudioChannelSet::stereo()
        && layout.inputBuses[1] == juce::AudioChannelSet::stereo()
        && layout.outputBuses[0] == juce::AudioChannelSet::stereo(); }
    const juce::String getName() const override { return "Offline exclusion sidechain control"; }
    void prepareToPlay(double, int) override {}
    void releaseResources() override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    bool hasEditor() const override { return false; }
    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
};
}

juce::var runOfflineMachineTests()
{
    PluginLibrary library;
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* entry = new juce::DynamicObject(); entry->setProperty("name", name); entry->setProperty("passed", passed);
        cases.add(juce::var(entry)); failed += !passed;
    };
    const auto input = programme();
    {
        ProcessGraph graph; graph.protection = false; graph.lanes[0]->slots.push_back(unavailable());
        auto& slot = *graph.lanes[0]->slots[0]; const auto id = slot.instanceId; const auto state = slot.missingState;
        const auto old = graph.session();
        check("legacy missing machine has no exclusion field or feature and still blocks", !old["lanes"][0]["slots"][0].hasProperty("offlineExcluded")
            && !declared(old) && graph.hasMissing() && graph.hasBlockingMissing() && graph.prepare(48000,64).isNotEmpty());
        slot.bypass = true; slot.hostMix = 0;
        check("ordinary bypass and dry MIX do not authorize missing-machine rendering", graph.prepare(48000,64).isNotEmpty());
        check("exclusion validates stopped target coordinates", graph.setMissingSlotExcluded(9,0,true).isNotEmpty()
            && graph.setMissingSlotExcluded(0,1,true).isNotEmpty() && !slot.offlineExcluded);
        const auto generation = graph.controlChangeGeneration();
        const bool excluded = graph.setMissingSlotExcluded(0,0,true).isEmpty();
        check("explicit exclusion preserves original controls identity and opaque state", excluded && slot.offlineExcluded
            && slot.bypass && slot.hostMix == 0 && slot.instanceId == id && slot.missingState == state
            && graph.controlChangeGeneration() > generation && graph.hasMissing() && !graph.hasBlockingMissing());
        const bool ready = graph.prepare(48000,64).isEmpty();
        check("excluded machine passes exact stereo PCM without invented delay", ready && graph.pdcLatency == 0 && slot.latency == 0
            && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::finite
            && graph.preparedInputHistory().samples == 0 && matches(render(graph,input),input));
        check("prepared graph refuses exclusion mutation", graph.setMissingSlotExcluded(0,0,false).isNotEmpty() && slot.offlineExcluded);
        graph.running = true;
        check("running graph refuses exclusion mutation", graph.setMissingSlotExcluded(0,0,false).isNotEmpty() && slot.offlineExcluded);
        graph.stop();
        slot.nodeGainDb = -6;
        const auto gain = juce::Decibels::decibelsToGain(-6.0f);
        const bool gainReady = graph.prepare(48000,64).isEmpty();
        check("excluded machine retains host output trim on the first sample", gainReady && matches(render(graph,input),input,gain));
        slot.nodeGainDb = 0;
        Pcm steady{std::vector<float>(1100,.125f),std::vector<float>(1100,-.25f)};
        const auto smoothed = render(graph,steady);
        check("excluded host output trim retains normal 20ms smoothing", gainReady && smoothed[0][0] > .125f * gain
            && smoothed[0][0] < .125f && smoothed[0].back() == .125f && smoothed[1].back() == -.25f);
        graph.stop();
        check("cancel exclusion leaves missing state intact and restores preparation refusal", graph.setMissingSlotExcluded(0,0,false).isEmpty()
            && !slot.offlineExcluded && !slot.processor && slot.missingState == state && slot.bypass && slot.hostMix == 0
            && graph.hasBlockingMissing() && !declared(graph.session()) && graph.prepare(48000,64).isNotEmpty());
    }
    {
        ProcessGraph graph; graph.protection = false; graph.lanes[0]->slots.push_back(unavailable(true));
        auto& slot = *graph.lanes[0]->slots[0]; slot.bypass = true; slot.hostMix = .375f; slot.nodeGainDb = -3;
        const auto id = slot.instanceId;
        std::vector<Route> routes; pair(routes,ProcessGraph::inputMachineId,id); pair(routes,ProcessGraph::inputMachineId,id,1);
        pair(routes,id,ProcessGraph::outputMachineId);
        const bool setup = graph.setRoutingConnections(routes).isEmpty() && graph.setMissingSlotExcluded(0,0,true).isEmpty();
        auto document = graph.session();
        document.getDynamicObject()->setProperty("futureDocument", "kept");
        auto record = document["lanes"][0]["slots"][0];
        record.getDynamicObject()->setProperty("futureSlot", "kept");
        record["identity"].getDynamicObject()->setProperty("futureIdentity", "kept");
        record["locator"].getDynamicObject()->setProperty("futureLocator", "kept");
        document["routing"].getDynamicObject()->setProperty("futureRouting", "kept");
        document["routing"]["connections"][0].getDynamicObject()->setProperty("futureCable", "kept");
        ProcessGraph restored; juce::String error;
        const bool loaded = setup && restored.loadSession(document,library).isEmpty(); const auto again = restored.session(&error);
        const auto saved = again["lanes"][0]["slots"][0];
        check("excluded missing state description identity locator controls extensions and cables round trip", loaded && error.isEmpty()
            && declared(again) && restored.lanes[0]->slots[0]->offlineExcluded && !restored.lanes[0]->slots[0]->processor
            && restored.routingConnections() == routes && saved["instanceId"].toString() == id
            && saved["state"] == record["state"] && saved["description"] == record["description"]
            && bytes(saved["identity"]) == bytes(record["identity"]) && bytes(saved["locator"]) == bytes(record["locator"])
            && saved["futureSlot"].toString() == "kept" && again["futureDocument"].toString() == "kept"
            && again["routing"]["futureRouting"].toString() == "kept" && again["routing"]["connections"][0]["futureCable"].toString() == "kept"
            && bool(saved["bypass"]) && float(saved["hostMix"]) == .375f && float(saved["nodeGainDb"]) == -3
            && bool(saved["externalSidechain"]));
        const auto snapshot = bytes(restored.session()); auto* original = loaded ? restored.lanes[0]->slots[0].get() : nullptr;
        PluginRecord candidate(slot.description); candidate.nativeId = slot.identity["value"].toString();
        candidate.fileOrIdentifier = "offline-machine-still-missing.clap";
        check("failed explicit relink retains the excluded original atomically", loaded && ProcessGraph::canRelink(slot,candidate)
            && restored.relinkSlot(0,0,candidate,library).isNotEmpty() && restored.lanes[0]->slots[0].get() == original
            && restored.lanes[0]->slots[0]->offlineExcluded && bytes(restored.session()) == snapshot);
        // Replacement preview must add/remove the declaration in the same
        // candidate document, without changing the retained graph.
        auto replacement = library.builtin("Trim"); replacement->externalSidechain = false;
        ProcessGraph previewSource; previewSource.lanes[0]->slots.push_back(unavailable());
        previewSource.setMissingSlotExcluded(0,0,true);
        auto preview = previewSource.previewSlotEdit(0,0,*replacement,&error);
        ProcessGraph validation;
        check("replacement preview removes final exclusion feature atomically", error.isEmpty() && preview.isObject() && !declared(preview)
            && validation.loadSession(preview,library).isEmpty() && previewSource.lanes[0]->slots[0]->offlineExcluded);
        auto excludedCandidate = unavailable(); excludedCandidate->offlineExcluded = true;
        preview = validation.previewSlotEdit(0,0,*excludedCandidate,&error);
        check("replacement preview adds exclusion field and feature together", error.isEmpty() && declared(preview)
            && bool(preview["lanes"][0]["slots"][0]["offlineExcluded"]) && validation.loadSession(preview,library).isEmpty());
        for (int variant = 0; variant < 8; ++variant)
        {
            auto invalid = document.clone(); auto* object = invalid["lanes"][0]["slots"][0].getDynamicObject();
            if (variant == 0) object->setProperty("offlineExcluded", "true");
            if (variant == 1) object->setProperty("offlineExcluded", 1);
            if (variant == 2) object->setProperty("offlineExcluded", false);
            if (variant == 3) object->removeProperty("offlineExcluded");
            if (variant == 4) invalid["requiredFeatures"].getArray()->removeFirstMatchingValue(juce::var(feature));
            if (variant == 5) invalid["requiredFeatures"].getArray()->add(feature);
            if (variant == 6) invalid["requiredFeatures"].getArray()->add("offline-machine-exclusion-future");
            if (variant == 7)
            {
                object->setProperty("builtin", "Trim"); object->setProperty("identity",session::identity("Internal","builtin","Trim"));
                object->setProperty("externalSidechain",false);
                invalid["requiredFeatures"].getArray()->removeFirstMatchingValue(juce::var("external-sidechain-v1"));
            }
            check("malformed or undeclared exclusion refuses adoption atomically " + juce::String(variant), loaded
                && restored.loadSession(invalid,library).isNotEmpty() && restored.lanes[0]->slots[0].get() == original
                && bytes(restored.session()) == snapshot);
        }
    }
    {
        ProcessGraph graph; auto slot = unavailable();
        slot->description.pluginFormatName = "LV2"; slot->description.fileOrIdentifier = "urn:aura:offline-machine-test";
        slot->identity = session::identity("LV2","lv2-uri",slot->description.fileOrIdentifier);
        slot->locator = session::locator("unavailable-test-platform",slot->description.fileOrIdentifier,"");
        auto* overlay = new juce::DynamicObject(); overlay->setProperty("ids",juce::var(juce::Array<juce::var>{"gain"}));
        auto* value = new juce::DynamicObject(); value->setProperty("id","gain"); value->setProperty("value",.625);
        overlay->setProperty("values",juce::var(juce::Array<juce::var>{juce::var(value)})); slot->hostParameters = juce::var(overlay);
        graph.lanes[0]->slots.push_back(std::move(slot));
        const bool excluded = graph.setMissingSlotExcluded(0,0,true).isEmpty(); const auto saved = graph.session();
        ProcessGraph restored; const bool loaded = restored.loadSession(saved,library).isEmpty();
        check("excluded LV2 retains stable-ID host parameter overlay", excluded && loaded
            && bytes(restored.session()["lanes"][0]["slots"][0]["hostParameters"]) == bytes(saved["lanes"][0]["slots"][0]["hostParameters"]));
    }
    {
        ProcessGraph graph; graph.protection = false; graph.addLane();
        graph.lanes[0]->slots.push_back(unavailable()); graph.setMissingSlotExcluded(0,0,true);
        addDelay(graph,library,0,5); addDelay(graph,library,1,17);
        graph.master.slots.push_back(unavailable()); graph.setMissingSlotExcluded(-1,0,true); addDelay(graph,library,-1,3);
        const bool ready = graph.prepare(48000,64).isEmpty();
        check("excluded serial parallel and MASTER machines recompute PDC from remaining processors", ready && graph.pdcLatency == 20
            && graph.lanes[0]->slots[0]->latency == 0 && graph.master.slots[0]->latency == 0
            && matches(render(graph,input),input,2,20)); graph.stop();
    }
    for (bool excluded : {true,false})
    {
        ProcessGraph graph; graph.protection = false;
        auto machine = unavailable(true); const auto id = machine->instanceId;
        if (!excluded) machine->processor = std::make_unique<SidechainPass>();
        graph.lanes[0]->slots.push_back(std::move(machine));
        auto* key = addDelay(graph,library,0,17); const auto keyId = graph.lanes[0]->slots[1]->instanceId;
        if (excluded) graph.setMissingSlotExcluded(0,0,true);
        std::vector<Route> routes; pair(routes,ProcessGraph::inputMachineId,id); pair(routes,ProcessGraph::inputMachineId,keyId);
        pair(routes,keyId,id,1); pair(routes,id,ProcessGraph::outputMachineId);
        const bool ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,64).isEmpty();
        check(excluded ? "excluded detector ancestry cannot impose main PDC or run a key-only processor"
                       : "healthy sidechain retains detector PDC and processing", ready && graph.pdcLatency == (excluded ? 0 : 17)
            && matches(render(graph,input),input,1,excluded ? 0 : 17)
            && (excluded ? key->calls == 0 : key->calls > 0) && graph.routingConnections() == routes);
        graph.stop();
        if (excluded)
        {
            routes.erase(std::remove_if(routes.begin(),routes.end(),[&](const Route& route)
                { return route.destination == id && route.inputPort == 0; }),routes.end());
            const bool keyOnly = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,64).isEmpty();
            check("an excluded key-only machine has silent main output without promoting detector PCM", keyOnly
                && graph.pdcLatency == 0 && matches(render(graph,input),input,0)); graph.stop();
        }
    }
    {
        ProcessGraph graph; auto builtin = library.builtin("Trim"); graph.lanes[0]->slots.push_back(std::move(builtin));
        check("healthy built-in refuses exclusion", graph.setMissingSlotExcluded(0,0,true).isNotEmpty() && !graph.lanes[0]->slots[0]->offlineExcluded);
        graph.lanes[0]->slots[0]->processor.reset();
        check("missing or damaged built-in also refuses exclusion", graph.setMissingSlotExcluded(0,0,true).isNotEmpty()
            && graph.hasBlockingMissing() && graph.prepare(48000,64).isNotEmpty());
        auto healthy = unavailable(); healthy->processor = std::make_unique<SidechainPass>();
        graph.lanes[0]->slots[0] = std::move(healthy);
        check("healthy external provider refuses exclusion", graph.setMissingSlotExcluded(0,0,true).isNotEmpty() && !graph.lanes[0]->slots[0]->offlineExcluded);
    }
    {
        ProcessGraph excluded, reference; excluded.protection = false; reference.protection = false;
        excluded.lanes[0]->slots.push_back(unavailable()); const auto id = excluded.lanes[0]->slots[0]->instanceId;
        const bool ready = excluded.setMissingSlotExcluded(0,0,true).isEmpty()
            && excluded.setOversamplingFactor(2).isEmpty() && reference.setOversamplingFactor(2).isEmpty()
            && excluded.setRoutingConnections({{"INPUT",0,id,0,0},{"INPUT",1,id,1,0},{id,0,"OUTPUT",0,0},{id,1,"OUTPUT",1,0}}).isEmpty()
            && reference.setRoutingConnections({{"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}}).isEmpty()
            && excluded.prepare(48000,64).isEmpty() && reference.prepare(48000,64).isEmpty();
        const auto actual = ready ? render(excluded,input) : Pcm{}, control = ready ? render(reference,input) : Pcm{};
        check("2x excluded machine retains exact empty-path PCM FIR delay and internal peak", ready
            && excluded.pdcLatency == reference.pdcLatency && excluded.pdcLatency > 0
            && excluded.lanes[0]->slots[0]->latency == 0 && actual == control && excluded.lanes[0]->slots[0]->nodePeak.load() > 0);
        excluded.stop(); reference.stop();
    }
    auto* report = new juce::DynamicObject(); report->setProperty("count",cases.size()); report->setProperty("failed",failed);
    report->setProperty("cases",juce::var(cases));
    report->setProperty("claimLimit","Device-independent graph and retained synthetic missing records; no audio device, acoustics, long-run qualification or real-provider relink acceptance.");
    return juce::var(report);
}
}
