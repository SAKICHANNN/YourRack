#include "ProcessGraph.h"
#include "session/SessionSlotFeatures.h"
#include "MachineStorage.h"
#include "PluginLibrary.h"
#include "SpectralProcessor.h"
#include "ColorProcessor.h"
#include "MatrixIrProcessor.h"
#include "GraphicEqProcessor.h"
#include "ParametricEqProcessor.h"
#include "CrossfeedProcessor.h"
#include "ChannelAlignmentProcessor.h"
#include "PeakLimiterProcessor.h"
#include "CompressorProcessor.h"
#include "DynamicEqProcessor.h"
#include "IntuitiveProcessor.h"
#include "TransparentToneProcessor.h"
#include "QShelfProcessor.h"
#include "BandLimitProcessor.h"
#include "StereoFieldProcessor.h"
#include "MidSideProcessor.h"
#include "LoudnessProcessor.h"
#include "SpectrumProcessor.h"
#include "Vst3Identity.h"
#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

namespace aura
{
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<float>::is_always_lock_free
              && std::atomic<bool>::is_always_lock_free
              && std::atomic<ProcessGraph::RmsMatchState>::is_always_lock_free
              && std::atomic<ProcessGraph::MatchMetric>::is_always_lock_free);
class SlotParameterObservation final : private juce::AudioProcessorParameter::Listener,
                                       private juce::AudioProcessorListener
{
  public:
    SlotParameterObservation(juce::AudioProcessor& processor, std::atomic<uint64_t>& counter) : generation(counter)
    {
        for (auto* parameter : processor.getParameters()) if (parameter) parameters.push_back(parameter);
        for (auto* parameter : parameters) parameter->addListener(this);
#if AURA_ENABLE_CLAP
        clap = dynamic_cast<ClapPlugin*>(&processor);
        if (clap) clap->observeParameterChanges(&generation);
#endif
        graphic = dynamic_cast<GraphicEqProcessor*>(&processor);
        if (graphic) graphic->observeCurveChanges(&generation);
        parametric = dynamic_cast<ParametricEqProcessor*>(&processor);
        if (parametric) parametric->observeLinearChanges(&generation);
        shelf = dynamic_cast<QShelfProcessor*>(&processor);
        if (shelf) shelf->observeLinearChanges(&generation);
        observedProcessor = &processor;
        processor.addListener(this);
    }
    ~SlotParameterObservation() override { detach(); }
    void detach() noexcept
    {
        if (graphic) graphic->observeCurveChanges(nullptr);
        graphic = nullptr;
        if (parametric) parametric->observeLinearChanges(nullptr);
        parametric = nullptr;
        if (shelf) shelf->observeLinearChanges(nullptr);
        shelf = nullptr;
        if (observedProcessor) observedProcessor->removeListener(this);
        observedProcessor = nullptr;
#if AURA_ENABLE_CLAP
        if (clap) clap->observeParameterChanges(nullptr);
        clap = nullptr;
#endif
        for (auto* parameter : parameters) parameter->removeListener(this);
        parameters.clear();
    }
    bool latencyChangePending() const noexcept { return latencyChanged.load(std::memory_order_acquire); }
  private:
    void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override {}
    void audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails& details) override
    {
        // Presets and opaque state (for example an IR) can change the sound
        // without parameter callbacks. Never reuse a previous match/trim after
        // the plugin has announced such an edit; no state read is needed here.
        if (details.programChanged || details.nonParameterStateChanged)
            generation.fetch_add(1, std::memory_order_acq_rel);
        // Never read JUCE's plain latencySamples from this callback or another
        // thread. A change is sticky until stopped preparation replaces us.
        if (details.latencyChanged) latencyChanged.store(true, std::memory_order_release);
    }
    void parameterValueChanged(int, float) override { generation.fetch_add(1, std::memory_order_acq_rel); }
    void parameterGestureChanged(int, bool) override {}
    std::atomic<uint64_t>& generation;
    std::vector<juce::AudioProcessorParameter*> parameters;
#if AURA_ENABLE_CLAP
    ClapPlugin* clap = nullptr;
#endif
    juce::AudioProcessor* observedProcessor = nullptr;
    GraphicEqProcessor* graphic = nullptr;
    ParametricEqProcessor* parametric = nullptr;
    QShelfProcessor* shelf = nullptr;
    std::atomic<bool> latencyChanged{false};
};
SlotProcessor::~SlotProcessor() { reset(); }
void SlotProcessor::reset(juce::AudioProcessor* replacement) noexcept
{
    // Detach explicitly even if another stopped owner temporarily holds a
    // strong observation handle. Never rely on raw parameter survival.
    if (observation) observation->detach();
    observation.reset();
    vst3 = nullptr;
    value.reset(replacement);
}
std::shared_ptr<SlotParameterObservation> SlotProcessor::observeParameters(std::atomic<uint64_t>& generation)
{
    if (observation) observation->detach();
    observation = value ? std::make_shared<SlotParameterObservation>(*value, generation) : nullptr;
    return observation;
}
bool SlotProcessor::latencyChangePending() const noexcept
{
    return observation && observation->latencyChangePending();
}
void SlotProcessor::deferLifecycleRestarts() noexcept
{
    if (auto* plugin = dynamic_cast<juce::AudioPluginInstance*>(value.get()))
        vst3 = plugin->getVST3Client();
    if (vst3) vst3->deferComponentRestarts();
}
bool SlotProcessor::lifecycleRestartPending(bool includeLatency) const noexcept
{
    return vst3 && vst3->componentRestartPending(includeLatency);
}
namespace
{
using Route = ProcessGraph::RouteConnection;
using Endpoint = ProcessGraph::RouteEndpoint;
bool validEndpointGain(float value) noexcept
{ return std::isfinite(value) && value >= -60.0f && value <= 18.0f; }
bool validHostMix(float value) noexcept
{ return std::isfinite(value) && value >= 0.0f && value <= 1.0f; }
constexpr const char* oversamplingFeature = "fullchain-oversampling-v1";
constexpr const char* outputGuardFeature = "output-lookahead-v1";
constexpr const char* externalSidechainFeature = "external-sidechain-v1";
constexpr const char* hostMixFeature = "host-mix-v1";
constexpr const char* offlineMachineFeature = "offline-machine-exclusion-v1";
constexpr const char* mixerInputFeature = "mixer-input-v1";
bool documentHasMixerInput(const juce::var& document)
{
    if (const auto* lanes = document["lanes"].getArray())
        for (const auto& lane : *lanes) if (lane.hasProperty("mixerInputId")) return true;
    return document["master"].hasProperty("mixerInputId");
}
bool documentHasOfflineExclusion(const juce::var& document)
{
    const auto excluded = [](const juce::var& lane)
    {
        if (const auto* slots = lane["slots"].getArray())
            for (const auto& slot : *slots)
                if (slot["offlineExcluded"].isBool() && bool(slot["offlineExcluded"])) return true;
        return false;
    };
    if (const auto* lanes = document["lanes"].getArray())
        for (const auto& lane : *lanes) if (excluded(lane)) return true;
    return excluded(document["master"]);
}
bool documentHasExternalSidechain(const juce::var& document)
{
    const auto enabled = [](const juce::var& lane)
    {
        if (const auto* slots = lane["slots"].getArray())
            for (const auto& slot : *slots)
                if (slot["externalSidechain"].isBool() && bool(slot["externalSidechain"])) return true;
        return false;
    };
    if (const auto* lanes = document["lanes"].getArray())
        for (const auto& lane : *lanes) if (enabled(lane)) return true;
    return enabled(document["master"]);
}
bool documentHasHostMix(const juce::var& document)
{
    const auto mixed = [](const juce::var& lane)
    {
        if (const auto* slots = lane["slots"].getArray())
            for (const auto& slot : *slots)
            {
                const auto value = slot["hostMix"];
                if ((value.isDouble() || value.isInt() || value.isInt64()) && double(value) != 1.0) return true;
            }
        return false;
    };
    if (const auto* lanes = document["lanes"].getArray())
        for (const auto& lane : *lanes) if (mixed(lane)) return true;
    return mixed(document["master"]);
}
void updateSlotFeatures(juce::var document)
{
    juce::Array<juce::var> features;
    if (const auto* existing = document["requiredFeatures"].getArray())
        for (const auto& feature : *existing)
            if (feature.toString() != externalSidechainFeature && feature.toString() != hostMixFeature
                && feature.toString() != offlineMachineFeature) features.add(feature);
    if (documentHasExternalSidechain(document)) features.add(externalSidechainFeature);
    if (documentHasHostMix(document)) features.add(hostMixFeature);
    if (documentHasOfflineExclusion(document)) features.add(offlineMachineFeature);
    if (!features.isEmpty() || document.hasProperty("requiredFeatures"))
        document.getDynamicObject()->setProperty("requiredFeatures", juce::var(features));
}
bool validOversamplingFactor(int factor) noexcept { return factor == 1 || factor == 2 || factor == 4 || factor == 8; }
bool supportedInternalRate(double rate, int factor) noexcept
{ return std::isfinite(rate) && rate >= 8000 && rate * factor <= 384000; }
juce::String readProcessing(const juce::var& document, int& factor, ProcessGraph::OutputGuardMode& guardMode)
{
    factor = 1;
    guardMode = ProcessGraph::OutputGuardMode::hardClip;
    if (document.hasProperty("processing"))
    {
        const auto processing = document["processing"];
        if (!processing.isObject()) return "Invalid processing setup.";
        if (processing.hasProperty("oversampling"))
        {
            const auto value = processing["oversampling"];
            if ((!value.isInt() && !value.isInt64()) || (juce::int64(value) != 1 && juce::int64(value) != 2 && juce::int64(value) != 4 && juce::int64(value) != 8))
                return "Unsupported full-chain oversampling factor. Choose 1x, 2x, 4x or 8x.";
            factor = int(value);
        }
        if (processing.hasProperty("outputGuardMode"))
        {
            const auto value = processing["outputGuardMode"];
            if (!value.isString() || (value.toString() != "clip" && value.toString() != "lookahead"))
                return "Unsupported output protection mode.";
            if (value.toString() == "lookahead") guardMode = ProcessGraph::OutputGuardMode::lookahead;
        }
    }
    bool declared = false, guardDeclared = false, sidechainDeclared = false, hostMixDeclared = false, offlineDeclared = false, mixerInputDeclared = false;
    if (document.hasProperty("requiredFeatures"))
    {
        const auto* features = document["requiredFeatures"].getArray();
        if (!features || features->size() > 32) return "Invalid required processing features.";
        for (const auto& feature : *features)
        {
            if (!feature.isString()) return "Session requires unsupported processing semantics.";
            if (feature.toString() == oversamplingFeature && !declared) declared = true;
            else if (feature.toString() == outputGuardFeature && !guardDeclared) guardDeclared = true;
            else if (feature.toString() == externalSidechainFeature && !sidechainDeclared) sidechainDeclared = true;
            else if (feature.toString() == hostMixFeature && !hostMixDeclared) hostMixDeclared = true;
            else if (feature.toString() == offlineMachineFeature && !offlineDeclared) offlineDeclared = true;
            else if (feature.toString() == mixerInputFeature && !mixerInputDeclared) mixerInputDeclared = true;
            else return "Session requires unsupported processing semantics.";
        }
    }
    if (factor > 1 && !declared) return "Full-chain oversampling requires its processing feature declaration.";
    if (declared && (factor == 1 || !document["processing"].hasProperty("oversampling")))
        return "Full-chain oversampling feature and factor disagree.";
    if (guardDeclared != (guardMode == ProcessGraph::OutputGuardMode::lookahead))
        return "Output protection mode and required feature disagree.";
    if (sidechainDeclared != documentHasExternalSidechain(document))
        return "External sidechain and required feature disagree.";
    if (hostMixDeclared != documentHasHostMix(document))
        return "Host mix and required feature disagree.";
    if (offlineDeclared != documentHasOfflineExclusion(document))
        return "Offline machine exclusion and required feature disagree.";
    if (mixerInputDeclared != documentHasMixerInput(document) || (mixerInputDeclared && session::version(document) != 3))
        return "Mixer input endpoints require explicit routing and their required feature.";
    return {};
}
bool validMachineId(const juce::String& id)
{
    if (id.isEmpty() || id.length() > 96) return false;
    for (const auto character : id)
        if (!((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')
            || (character >= '0' && character <= '9') || character == '-' || character == '_' || character == '.')) return false;
    return true;
}
juce::String validateMixerInputRecord(const juce::var& record, bool branch)
{
    if (!record.hasProperty("mixerInputId")) return {};
    const auto value = record["mixerInputId"];
    if (!branch || !value.isString() || !validMachineId(value.toString()))
        return "Invalid resident mixer input ID.";
    return {};
}
bool validPresentation(const juce::var& value)
{
    if (!value.isObject() || juce::JSON::toString(value).getNumBytesAsUTF8() > 64 * 1024) return false;
    if (value.hasProperty("mode") && value["mode"].toString() != "node" && value["mode"].toString() != "mixer") return false;
    if (value.hasProperty("nodes"))
    {
        const auto* nodes = value["nodes"].getDynamicObject();
        if (!nodes || nodes->getProperties().size() > PatchGraph::maxNodes) return false;
        for (const auto& entry : nodes->getProperties())
        {
            if (!validMachineId(entry.name.toString()) || !entry.value.isObject()) return false;
            for (const char* axis : {"x", "y"})
            {
                const auto coordinate = entry.value[axis];
                if ((!coordinate.isInt() && !coordinate.isInt64() && !coordinate.isDouble())
                    || !std::isfinite(double(coordinate)) || double(coordinate) < 0 || double(coordinate) > 16384) return false;
            }
        }
    }
    return true;
}
juce::String routeDescription(const std::vector<Endpoint>& endpoints, const std::vector<Route>& routes,
    std::vector<PatchGraph::Node>& nodes, std::vector<PatchGraph::Connection>& cables)
{
    if (routes.size() > size_t(PatchGraph::maxConnections)) return "Too many patch cables.";
    for (size_t index = 0; index < endpoints.size(); ++index)
    {
        const auto& endpoint = endpoints[index];
        if (!validMachineId(endpoint.id)) return "Invalid machine instance ID.";
        for (size_t previous = 0; previous < index; ++previous)
            if (endpoints[previous].id == endpoint.id) return "Duplicate machine instance ID.";
        const int id = int(index * 2);
        nodes.push_back({id, endpoint.kind, 0, endpoint.kind == PatchGraph::Kind::processor ? endpoint.inputPorts : 1});
        if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane >= 0)
        {
            nodes.push_back({id + 1, PatchGraph::Kind::processor, 0});
            for (int channel = 0; channel < 2; ++channel) cables.push_back({id, channel, id + 1, channel, 0});
        }
    }
    const auto find = [&](const juce::String& id) -> size_t
    { for (size_t index = 0; index < endpoints.size(); ++index) if (endpoints[index].id == id) return index; return endpoints.size(); };
    for (const auto& endpoint : endpoints)
    {
        if (endpoint.inputEndpoint.isNotEmpty())
        {
            const auto input = find(endpoint.inputEndpoint);
            if (endpoint.kind != PatchGraph::Kind::mixer || endpoint.lane < 0 || endpoint.slot != -1
                || input == endpoints.size() || endpoints[input].kind != PatchGraph::Kind::mixer
                || endpoints[input].lane != -2 || endpoints[input].slot != -1 || endpoints[input].inputPorts != 8
                || endpoints[input].id == ProcessGraph::sumMachineId)
                return "Invalid resident mixer input binding.";
        }
        if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane < 0 && endpoint.id != ProcessGraph::sumMachineId)
        {
            int owners = 0;
            for (const auto& owner : endpoints) owners += owner.inputEndpoint == endpoint.id;
            if (endpoint.lane != -2 || endpoint.slot != -1 || endpoint.inputPorts != 8 || owners != 1)
                return "Resident mixer input must have one channel owner.";
        }
    }
    for (const auto& route : routes)
    {
        const auto from = find(route.source), to = find(route.destination);
        if (from == endpoints.size() || to == endpoints.size()) return "Patch cable refers to an unknown machine.";
        if (route.inputPort < 0 || route.inputPort >= endpoints[to].inputPorts) return "Invalid machine input port.";
        const auto& source = endpoints[from];
        const int output = int(from * 2) + (source.kind == PatchGraph::Kind::mixer && source.lane >= 0 ? 1 : 0);
        cables.push_back({output, route.sourceChannel, int(to * 2), route.destinationChannel, route.inputPort});
    }
    return {};
}
bool readRoute(const juce::var& value, Route& route)
{
    if (!value.isObject() || !value["source"].isString() || !value["destination"].isString()
        || !value["sourceChannel"].isInt() || !value["destinationChannel"].isInt() || !value["inputPort"].isInt()) return false;
    route = {value["source"].toString(), int(value["sourceChannel"]), value["destination"].toString(),
        int(value["destinationChannel"]), int(value["inputPort"])};
    return true;
}
juce::String readRoutes(const juce::var& record, std::vector<Route>& routes)
{
    const auto* cables = record["connections"].getArray();
    if (!record.isObject() || !cables || cables->size() > PatchGraph::maxConnections) return "Invalid explicit routing document.";
    routes.reserve(size_t(cables->size()));
    for (const auto& value : *cables)
    { Route route; if (!readRoute(value, route)) return "Invalid persisted patch cable."; routes.push_back(std::move(route)); }
    return {};
}
juce::var writeRoutes(const juce::var& original, const std::vector<Route>& routes)
{
    auto result = original.isObject() ? original.clone() : juce::var(new juce::DynamicObject());
    juce::Array<juce::var> values;
    for (const auto& route : routes)
    {
        juce::var saved;
        if (const auto* previous = original["connections"].getArray())
            for (const auto& value : *previous)
            { Route old; if (readRoute(value, old) && old == route) { saved = value.clone(); break; } }
        if (!saved.isObject()) saved = juce::var(new juce::DynamicObject());
        auto* object = saved.getDynamicObject();
        object->setProperty("source", route.source); object->setProperty("sourceChannel", route.sourceChannel);
        object->setProperty("destination", route.destination); object->setProperty("destinationChannel", route.destinationChannel);
        object->setProperty("inputPort", route.inputPort); values.add(saved);
    }
    result.getDynamicObject()->setProperty("connections", juce::var(values)); return result;
}
// Validate instance IDs before provider construction. Legacy documents receive
// fresh IDs only when absent; explicit documents must supply every identity.
juce::String documentMachineIds(juce::var document, bool required)
{
    juce::StringArray seen{ProcessGraph::inputMachineId, ProcessGraph::sumMachineId};
    const auto identify = [&](juce::var value, bool monitor) -> juce::String
    {
        auto id = value["instanceId"];
        if (id.isVoid() && !required)
        { id = monitor ? juce::String(ProcessGraph::outputMachineId) : juce::Uuid().toString(); value.getDynamicObject()->setProperty("instanceId", id); }
        if (!id.isString() || !validMachineId(id.toString()) || (monitor && id.toString() != ProcessGraph::outputMachineId)
            || (!monitor && id.toString() == ProcessGraph::outputMachineId)) return "Invalid machine instance ID.";
        if (seen.contains(id.toString())) return "Duplicate machine instance ID.";
        seen.add(id.toString()); return {};
    };
    const auto lane = [&](juce::var value, bool monitor) -> juce::String
    {
        if (auto error = identify(value, monitor); error.isNotEmpty()) return error;
        if (auto error = validateMixerInputRecord(value, !monitor); error.isNotEmpty()) return error;
        if (value.hasProperty("mixerInputId"))
        {
            const auto id = value["mixerInputId"].toString();
            if (id == ProcessGraph::outputMachineId || seen.contains(id)) return "Duplicate mixer input instance ID.";
            seen.add(id);
        }
        for (auto& slot : *value["slots"].getArray()) if (auto error = identify(slot, false); error.isNotEmpty()) return error;
        return {};
    };
    for (auto& value : *document["lanes"].getArray()) if (auto error = lane(value, false); error.isNotEmpty()) return error;
    return lane(document["master"], true);
}
std::vector<Endpoint> documentEndpoints(const juce::var& document)
{
    std::vector<Endpoint> endpoints{{ProcessGraph::inputMachineId,"Input",-2,-1,PatchGraph::Kind::source,0}};
    const auto addSlots = [&](const juce::var& lane, int index)
    {
        const auto& slots = *lane["slots"].getArray();
        for (int slot = 0; slot < slots.size(); ++slot)
            endpoints.push_back({slots[slot]["instanceId"].toString(),"Effect",index,slot,PatchGraph::Kind::processor,
                bool(slots[slot]["externalSidechain"]) ? 2 : 1});
    };
    const auto& lanes = *document["lanes"].getArray();
    for (int lane = 0; lane < lanes.size(); ++lane)
    {
        const auto input = lanes[lane]["mixerInputId"].toString();
        if (lanes[lane].hasProperty("mixerInputId"))
            endpoints.push_back({input, lanes[lane]["name"].toString() + " input SUM", -2, -1, PatchGraph::Kind::mixer, 8});
        addSlots(lanes[lane],lane);
        endpoints.push_back({lanes[lane]["instanceId"].toString(),lanes[lane]["name"].toString(),lane,-1,PatchGraph::Kind::mixer,8,input});
    }
    endpoints.push_back({ProcessGraph::sumMachineId,"Main mix",-2,-1,PatchGraph::Kind::mixer,8});
    addSlots(document["master"],-1);
    endpoints.push_back({ProcessGraph::outputMachineId,"Monitor output",-1,-1,PatchGraph::Kind::sink,1});
    return endpoints;
}
juce::var captureHostParameters(juce::AudioProcessor& processor, const Lv2HostParameters* observed, juce::String& error)
{
    juce::Array<juce::var> values, ids; juce::StringArray identities;
    const auto& parameters = processor.getParameters();
    if (parameters.size() > 4096) { error = "LV2 host parameter count exceeds the session limit."; return {}; }
    for (int index = 0; index < parameters.size(); ++index)
    {
        auto* parameter = parameters[index];
        auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*>(parameter);
        const auto id = hosted ? hosted->getParameterID() : juce::String();
        if (id.isEmpty() || id.length() > 1024 || identities.contains(id))
        { error = "Invalid LV2 host parameter identity or value."; return {}; }
        identities.add(id); ids.add(id);
        if (!observed || !observed->confirmed(index)) continue;
        const float value = parameter->getValue();
        if (!std::isfinite(value) || value < 0 || value > 1) { error = "Invalid LV2 host parameter value."; return {}; }
        auto* entry = new juce::DynamicObject(); entry->setProperty("id", id); entry->setProperty("value", value);
        values.add(juce::var(entry));
    }
    auto* state = new juce::DynamicObject(); state->setProperty("ids", juce::var(ids)); state->setProperty("values", juce::var(values)); return juce::var(state);
}
juce::String applyHostParameters(juce::AudioProcessor& processor, const juce::var& state)
{
    if (!state.isObject() || !state["ids"].isArray() || !state["values"].isArray()) return "Invalid LV2 host parameter overlay.";
    const auto& values = *state["values"].getArray(); const auto& ids = *state["ids"].getArray(); const auto& parameters = processor.getParameters();
    if (parameters.size() != ids.size() || ids.size() > 4096) return "LV2 host parameter identity set changed.";
    juce::StringArray actualIds; std::vector<juce::AudioProcessorParameter*> targets;
    for (auto* parameter : parameters)
    {
        auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*>(parameter);
        const auto id = hosted ? hosted->getParameterID() : juce::String();
        if (id.isEmpty() || actualIds.contains(id)) return "LV2 host parameter identity set changed.";
        actualIds.add(id);
    }
    for (const auto& id : ids) if (!actualIds.contains(id.toString())) return "LV2 host parameter identity set changed.";
    for (const auto& entry : values)
    {
        const int index = actualIds.indexOf(entry["id"].toString());
        if (index < 0) return "LV2 host parameter identity set changed.";
        targets.push_back(parameters[index]);
    }
    // Validate the whole identity set before mutating any parameter.
    for (int index = 0; index < values.size(); ++index)
        targets[static_cast<size_t>(index)]->setValueNotifyingHost(static_cast<float>(values[index]["value"]));
    return {};
}
}
void session::refreshSlotFeatures(const juce::var& document)
{
    updateSlotFeatures(document);
}
void Delay::prepare(int n)
{
    length = n;
    position = 0;
    ring.setSize(2, juce::jmax(1, n));
    ring.clear();
}
void Delay::process(juce::AudioBuffer<float> &b, int n) noexcept
{
    if (length <= 0 || n <= 0) return;
    auto* left = b.getWritePointer(0);
    auto* right = b.getWritePointer(1);
    auto* historyLeft = ring.getWritePointer(0);
    auto* historyRight = ring.getWritePointer(1);
    int cursor = position;
    if (length < 16)
    {
        // Short padding delays wrap too often to dispatch a range per wrap.
        for (int i = 0; i < n; ++i)
        {
            std::swap(left[i], historyLeft[cursor]);
            std::swap(right[i], historyRight[cursor]);
            if (++cursor == length) cursor = 0;
        }
    }
    else
    {
        for (int offset = 0; offset < n;)
        {
            const int count = std::min(n - offset, length - cursor);
            std::swap_ranges(left + offset, left + offset + count, historyLeft + cursor);
            std::swap_ranges(right + offset, right + offset + count, historyRight + cursor);
            offset += count;
            cursor += count;
            if (cursor == length) cursor = 0;
        }
    }
    position = cursor;
}
ProcessGraph::ProcessGraph()
{
    master.instanceId = outputMachineId;
    addLane();
    lanes[0]->name = "MAIN";
}
ProcessGraph::~ProcessGraph()
{
    if (resourcesLive) release();
}
ProcessGraph::MatchControls ProcessGraph::matchControls() const noexcept
{
    MatchControls result;
    result.laneCount = lanes.size();
    result.protection = protection.load(std::memory_order_relaxed);
    result.sourceGainDb = sourceGainDb.load(std::memory_order_relaxed);
    const auto capture = [](const Lane& lane, bool branch = true)
    {
        MatchLaneControls values;
        values.gainDb = lane.gainDb.load(std::memory_order_relaxed);
        values.pan = lane.pan.load(std::memory_order_relaxed);
        values.mute = lane.mute.load(std::memory_order_relaxed);
        values.solo = lane.solo.load(std::memory_order_relaxed);
        if (branch) values.outputConnected = lane.outputConnected.load(std::memory_order_relaxed);
        values.slots = lane.slots.size();
        for (size_t n = 0; n < std::min(lane.slots.size(), size_t(maxSlots)); ++n)
            if (lane.slots[n])
            {
                values.bypass[n] = lane.slots[n]->bypass.load(std::memory_order_relaxed);
                values.nodeGainDb[n] = lane.slots[n]->nodeGainDb.load(std::memory_order_relaxed);
                values.hostMix[n] = lane.slots[n]->hostMix.load(std::memory_order_relaxed);
                values.processors[n] = lane.slots[n]->processor.get();
            }
        return values;
    };
    for (size_t n = 0; n < std::min(lanes.size(), size_t(maxLanes)); ++n)
        if (lanes[n]) result.lanes[n] = capture(*lanes[n]);
    result.lanes[maxLanes] = capture(master, false);
    return result;
}
void ProcessGraph::noteControlChange() noexcept
{
    controlGeneration.fetch_add(1, std::memory_order_acq_rel);
}
bool ProcessGraph::setSourceGainDb(float value) noexcept
{
    if (!validEndpointGain(value)) return false;
    if (sourceGainDb.load(std::memory_order_relaxed) != value)
    { noteControlChange(); sourceGainDb.store(value, std::memory_order_relaxed); }
    return true;
}
bool ProcessGraph::setNodeGainDb(int index, size_t number, float value) noexcept
{
    if (!validEndpointGain(value)) return false;
    auto* lane = index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr;
    if (!lane || number >= lane->slots.size() || !lane->slots[number]) return false;
    auto& gain = lane->slots[number]->nodeGainDb;
    if (gain.load(std::memory_order_relaxed) != value)
    { noteControlChange(); gain.store(value, std::memory_order_relaxed); }
    return true;
}
bool ProcessGraph::setHostMix(int index, size_t number, float value) noexcept
{
    if (!validHostMix(value)) return false;
    auto* lane = index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr;
    if (!lane || number >= lane->slots.size() || !lane->slots[number]) return false;
    auto& mix = lane->slots[number]->hostMix;
    if (mix.load(std::memory_order_relaxed) != value)
    { noteControlChange(); mix.store(value, std::memory_order_relaxed); }
    return true;
}
bool ProcessGraph::setLaneOutputConnected(size_t index, bool connected) noexcept
{
    if (explicitRouting) return false; // Schema3 cable edits use explicit edges.
    if (running || prepared || resourcesLive || index >= lanes.size() || !lanes[index]) return false;
    auto& value = lanes[index]->outputConnected;
    if (value.load(std::memory_order_relaxed) != connected)
    {
        noteControlChange();
        value.store(connected, std::memory_order_relaxed);
    }
    return true;
}
bool ProcessGraph::canExternalSidechain(int index, size_t number) const
{
    if (running || prepared || resourcesLive) return false;
    const auto* lane = index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr;
    if (!lane || number >= lane->slots.size() || !lane->slots[number]) return false;
    const auto& slot = *lane->slots[number];
    if (slot.externalSidechain) return true; // A missing provider may still be explicitly disabled.
    if (!slot.processor || slot.builtin.isNotEmpty() || !PluginLibrary::supportsExternalSidechainFormat(slot.description.pluginFormatName)) return false;
    try { return PluginLibrary::supportsExternalSidechain(*slot.processor); }
    catch (...) { return false; }
}
std::vector<ProcessGraph::RouteEndpoint> ProcessGraph::routingEndpoints() const
{
    std::vector<RouteEndpoint> endpoints{{inputMachineId,"Input",-2,-1,PatchGraph::Kind::source,0}};
    const auto addSlots = [&](const Lane& lane, int index)
    {
        for (size_t slot = 0; slot < lane.slots.size(); ++slot)
        {
            const auto& value = *lane.slots[slot];
            const auto name = value.customName();
            endpoints.push_back({value.instanceId,name.isNotEmpty() ? name : value.description.name.isNotEmpty() ? value.description.name : value.builtin,
                index,int(slot),PatchGraph::Kind::processor,value.externalSidechain ? 2 : 1});
        }
    };
    for (size_t lane = 0; lane < lanes.size(); ++lane)
    {
        const auto input = lanes[lane]->sessionRecord["mixerInputId"].toString();
        if (lanes[lane]->sessionRecord.hasProperty("mixerInputId"))
            endpoints.push_back({input,lanes[lane]->name + " input SUM",-2,-1,PatchGraph::Kind::mixer,8});
        addSlots(*lanes[lane],int(lane));
        endpoints.push_back({lanes[lane]->instanceId,lanes[lane]->name,int(lane),-1,PatchGraph::Kind::mixer,8,input});
    }
    endpoints.push_back({sumMachineId,"Main mix",-2,-1,PatchGraph::Kind::mixer,8});
    addSlots(master,-1);
    endpoints.push_back({outputMachineId,"Monitor output",-1,-1,PatchGraph::Kind::sink,1});
    return endpoints;
}
std::vector<ProcessGraph::RouteConnection> ProcessGraph::routingConnections() const
{
    if (explicitRouting) return explicitConnections;
    std::vector<RouteConnection> routes;
    const auto connect = [&](const juce::String& source, const juce::String& destination, int port = 0)
    { for (int channel = 0; channel < 2; ++channel) routes.push_back({source,channel,destination,channel,port}); };
    for (size_t lane = 0; lane < lanes.size(); ++lane)
    {
        juce::String previous = inputMachineId;
        for (const auto& slot : lanes[lane]->slots) { connect(previous,slot->instanceId); previous=slot->instanceId; }
        connect(previous,lanes[lane]->instanceId);
        if (lanes[lane]->outputConnected) connect(lanes[lane]->instanceId,sumMachineId,int(lane));
    }
    juce::String previous=sumMachineId;
    for (const auto& slot : master.slots) { connect(previous,slot->instanceId); previous=slot->instanceId; }
    connect(previous,outputMachineId); return routes;
}
juce::String ProcessGraph::validateRoutingConnections(const std::vector<RouteConnection>& routes) const
{
    try
    {
        if (master.instanceId != outputMachineId) return "Invalid fixed monitor instance ID.";
        if (const auto error = validateMixerInputRecord(master.sessionRecord, false); error.isNotEmpty()) return error;
        for (const auto& lane : lanes)
        {
            if (const auto error = validateMixerInputRecord(lane->sessionRecord, true); error.isNotEmpty()) return error;
            if (!explicitRouting && lane->sessionRecord.hasProperty("mixerInputId"))
                return "Resident mixer inputs require explicit routing.";
        }
        std::vector<PatchGraph::Node> nodes; std::vector<PatchGraph::Connection> cables;
        if (const auto error=routeDescription(routingEndpoints(),routes,nodes,cables);error.isNotEmpty()) return error;
        PatchGraph validation; return validation.prepare(nodes,cables,1);
    }
    catch (...) { return "Cannot validate patch topology. Current routing retained."; }
}
juce::String ProcessGraph::setRoutingConnections(const std::vector<RouteConnection>& routes)
{
    if (running || prepared || resourcesLive) return "Stop and release before editing patch cables.";
    if (const auto error=validateRoutingConnections(routes);error.isNotEmpty()) return error;
    try
    {
        auto replacement=routes; auto record=writeRoutes(routingRecord,replacement);
        explicitConnections=std::move(replacement);routingRecord=std::move(record);explicitRouting=true;
        noteControlChange(); return {};
    }
    catch (...) { return "Cannot allocate patch connections. Current routing retained."; }
}
juce::String ProcessGraph::setMixerInputRouting(int index, const juce::String& inputId,
    const std::vector<RouteConnection>& routes, const juce::var& newPresentation)
{
    if (running || prepared || resourcesLive) return "Stop and release before editing mixer input routing.";
    if (index < 0 || size_t(index) >= lanes.size()) return "Invalid mixer input owner.";
    try
    {
        if (master.instanceId != outputMachineId) return "Invalid fixed monitor instance ID.";
        if (const auto error = validateMixerInputRecord(master.sessionRecord, false); error.isNotEmpty()) return error;
        for (const auto& lane : lanes)
            if (const auto error = validateMixerInputRecord(lane->sessionRecord, true); error.isNotEmpty()) return error;
        auto& lane = *lanes[size_t(index)];
        auto record = lane.sessionRecord.isObject() ? lane.sessionRecord.clone() : juce::var(new juce::DynamicObject());
        if (inputId.isEmpty()) record.getDynamicObject()->removeProperty("mixerInputId");
        else record.getDynamicObject()->setProperty("mixerInputId", inputId);
        if (const auto error = validateMixerInputRecord(record, true); error.isNotEmpty()) return error;
        auto endpoints = routingEndpoints();
        const auto previous = lane.sessionRecord["mixerInputId"].toString();
        if (previous.isNotEmpty())
            endpoints.erase(std::remove_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint)
                { return endpoint.id == previous && endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane == -2; }), endpoints.end());
        for (auto& endpoint : endpoints)
            if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane == index) endpoint.inputEndpoint = inputId;
        if (inputId.isNotEmpty()) endpoints.push_back({inputId,lane.name + " input SUM",-2,-1,PatchGraph::Kind::mixer,8});
        std::vector<PatchGraph::Node> nodes; std::vector<PatchGraph::Connection> cables;
        if (const auto error = routeDescription(endpoints, routes, nodes, cables); error.isNotEmpty()) return error;
        PatchGraph validation;
        if (const auto error = validation.prepare(nodes, cables, 1); error.isNotEmpty()) return error;
        auto replacement = routes;
        auto replacementRecord = writeRoutes(routingRecord, replacement);
        juce::var replacementSession;
        if (!newPresentation.isVoid())
        {
            if (!validPresentation(newPresentation)) return "Invalid cabinet presentation metadata.";
            replacementSession = sessionRecord.isObject() ? sessionRecord.clone() : juce::var(new juce::DynamicObject());
            replacementSession.getDynamicObject()->setProperty("cabinetPresentation", newPresentation.clone());
        }
        // All fallible work precedes adoption. No processor or opaque state is
        // replaced, and rejected proposals never invalidate live observations.
        lane.sessionRecord = std::move(record);
        explicitConnections = std::move(replacement);
        routingRecord = std::move(replacementRecord);
        if (!newPresentation.isVoid())
        {
            sessionRecord = std::move(replacementSession);
            ++presentationRevision;
        }
        explicitRouting = true;
        noteControlChange();
        return {};
    }
    catch (...) { return "Cannot allocate mixer input routing. Current graph retained."; }
}
juce::String ProcessGraph::restoreAutomaticRouting(bool reconnectOutputs)
{
    if (running || prepared || resourcesLive) return "Stop and release before restoring automatic wiring.";
    if (!explicitRouting && (!reconnectOutputs || std::all_of(lanes.begin(), lanes.end(), [](const auto& lane) { return bool(lane->outputConnected); }))) return {};
    try
    {
        if (master.instanceId != outputMachineId) return "Invalid fixed monitor instance ID.";
        if (const auto error = validateMixerInputRecord(master.sessionRecord, false); error.isNotEmpty()) return error;
        std::vector<RouteConnection> routes;
        const auto pair = [&](const juce::String& source, const juce::String& destination, int port = 0)
        { for (int channel = 0; channel < 2; ++channel) routes.push_back({source, channel, destination, channel, port}); };
        for (size_t lane = 0; lane < lanes.size(); ++lane)
        {
            juce::String previous = inputMachineId;
            for (const auto& slot : lanes[lane]->slots) { pair(previous, slot->instanceId); previous = slot->instanceId; }
            pair(previous, lanes[lane]->instanceId);
            if (reconnectOutputs || lanes[lane]->outputConnected)
                pair(lanes[lane]->instanceId, sumMachineId, int(lane));
        }
        juce::String previous = sumMachineId;
        for (const auto& slot : master.slots) { pair(previous, slot->instanceId); previous = slot->instanceId; }
        pair(previous, outputMachineId);
        auto endpoints = routingEndpoints();
        endpoints.erase(std::remove_if(endpoints.begin(), endpoints.end(), [](const auto& endpoint)
            { return endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane == -2 && endpoint.id != sumMachineId; }), endpoints.end());
        for (auto& endpoint : endpoints) endpoint.inputEndpoint.clear();
        std::vector<std::pair<size_t, juce::var>> records;
        for (size_t index = 0; index < lanes.size(); ++index)
            if (lanes[index]->sessionRecord.hasProperty("mixerInputId"))
            {
                auto record = lanes[index]->sessionRecord.clone();
                record.getDynamicObject()->removeProperty("mixerInputId");
                records.emplace_back(index, std::move(record));
            }
        std::vector<PatchGraph::Node> nodes; std::vector<PatchGraph::Connection> cables;
        if (const auto error = routeDescription(endpoints, routes, nodes, cables); error.isNotEmpty()) return error;
        PatchGraph validation;
        if (const auto error = validation.prepare(nodes, cables, 1); error.isNotEmpty()) return error;
        noteControlChange();
        for (auto& entry : records) lanes[entry.first]->sessionRecord = std::move(entry.second);
        explicitRouting = false; explicitConnections.clear(); routingRecord = juce::var();
        if (reconnectOutputs)
            for (auto& lane : lanes) lane->outputConnected.store(true, std::memory_order_relaxed);
        return {};
    }
    catch (...) { return "Cannot restore automatic wiring. Current connections retained."; }
}
juce::String ProcessGraph::reconcileRoutingAfterStructureEdit()
{
    if (running || prepared || resourcesLive) return "Stop and release before reconciling patch machines.";
    if (!explicitRouting) return {};
    try
    {
        const auto endpoints=routingEndpoints();
        const auto exists=[&](const juce::String& id)
        { return std::any_of(endpoints.begin(),endpoints.end(),[&](const auto& endpoint){return endpoint.id==id;}); };
        std::vector<RouteConnection> retained;retained.reserve(explicitConnections.size());
        for(const auto& route:explicitConnections) if(exists(route.source)&&exists(route.destination)) retained.push_back(route);
        return setRoutingConnections(retained);
    }
    catch (...) { return "Cannot reconcile patch machines. Current connections retained."; }
}
float ProcessGraph::matchDifferenceTarget() const noexcept
{
    const auto generation = controlGeneration.load(std::memory_order_acquire);
    if (trimGeneration.load(std::memory_order_acquire) != generation) return 0;
    const auto difference = matchDifferenceDb.load(std::memory_order_relaxed);
    return controlGeneration.load(std::memory_order_acquire) == generation ? difference : 0;
}
float ProcessGraph::rmsMatchWetTrimDb() const noexcept { return -std::max(0.0f, matchDifferenceTarget()); }
float ProcessGraph::rmsMatchReferenceTrimDb() const noexcept { return std::min(0.0f, matchDifferenceTarget()); }
bool ProcessGraph::canAuditionChannel(int lane) const noexcept
{
    if (!prepared || lane < 0 || size_t(lane) >= lanes.size()
        || preparedAuditionIndices[size_t(lane)] < 0) return false;
    // Use the same cached output ancestry as the legacy solo processor. Do
    // not silently override an old saved solo or promise an audible selection.
    for (const auto* strip : patchSoloLanes)
        if (strip->solo.load(std::memory_order_relaxed)) return false;
    return true;
}
bool ProcessGraph::setChannelAudition(int lane) noexcept
{
    if (lane < -1 || (lane >= 0 && !canAuditionChannel(lane))) return false;
    if (auditionLane.load(std::memory_order_acquire) == lane) return true;
    // Invalidate both a captured result and applied trims before publishing
    // the selection. Audio-owned gain smoothers return to unity normally.
    resetRmsMatch();
    if (lane >= 0)
    {
        referenceInput.store(false, std::memory_order_relaxed);
        differenceAudition.store(false, std::memory_order_relaxed);
    }
    auditionLane.store(lane, std::memory_order_release);
    return true;
}
bool ProcessGraph::setDifferenceAudition(bool enabled) noexcept
{
    const auto state = rmsMatchState();
    if (enabled && (!prepared || !running.load(std::memory_order_acquire)
        || referenceInput.load(std::memory_order_relaxed) || channelAuditionLane() >= 0
        || state == RmsMatchState::requested || state == RmsMatchState::measuring)) return false;
    differenceAudition.store(enabled, std::memory_order_relaxed);
    return true;
}
bool ProcessGraph::requestRmsMatch() noexcept
{
    return requestMatch(MatchMetric::rms);
}
bool ProcessGraph::requestLoudnessMatch() noexcept
{
    return requestMatch(MatchMetric::shortTermLoudness);
}
bool ProcessGraph::requestMatch(MatchMetric metric) noexcept
{
    const auto state = rmsMatchState();
    if (!prepared || channelAuditionLane() >= 0 || differenceAuditionActive() || !running.load(std::memory_order_acquire)
        || (state != RmsMatchState::idle && state != RmsMatchState::completed)) return false;
    const auto generation = controlGeneration.load(std::memory_order_acquire);
    const auto controls = matchControls();
    if (controlGeneration.load(std::memory_order_acquire) != generation) return false;
    requestedGeneration = generation;
    requestedControls = controls;
    requestedMetric.store(metric, std::memory_order_relaxed);
    matchRequestedAt = std::chrono::steady_clock::now();
    matchState.store(RmsMatchState::requested, std::memory_order_release);
    return true;
}
bool ProcessGraph::readRmsMatch(RmsMatch& result) const noexcept
{
    if (rmsMatchState() != RmsMatchState::completed) return false;
    result = matchResult;
    if (!prepared || !running.load(std::memory_order_acquire)) result.issue = RmsMatchIssue::stopped;
    else if (result.generation != controlGeneration.load(std::memory_order_acquire)
             || requestedControls != matchControls()) result.issue = RmsMatchIssue::changed;
    else
    {
        // Audio performs no clock calls. The wall-time estimate is conservative
        // for interrupted callbacks; the frame age also catches fast offline use.
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - matchRequestedAt).count();
        const double expectedCompletion = double(result.settleFrames + result.measuredFrames) / rate;
        const auto currentFrame = processedFrames.load(std::memory_order_acquire);
        if (elapsed > expectedCompletion + 10.0
            || (currentFrame >= result.completedFrame && double(currentFrame - result.completedFrame) > rate * 10.0))
            result.issue = RmsMatchIssue::expired;
    }
    return true;
}
bool ProcessGraph::applyRmsMatch() noexcept
{
    if (channelAuditionLane() >= 0 || differenceAuditionActive()) return false;
    RmsMatch result;
    if (!readRmsMatch(result) || result.issue != RmsMatchIssue::none) return false;
    matchDifferenceDb.store(result.referenceTrimDb - result.wetTrimDb, std::memory_order_relaxed);
    trimGeneration.store(result.generation, std::memory_order_release);
    return result.generation == controlGeneration.load(std::memory_order_acquire);
}
void ProcessGraph::resetRmsMatch() noexcept
{
    noteControlChange();
    // Generation invalidation makes the audio target unity without touching its
    // smoothers. Requested/measuring captures finish as changed on next process.
    const auto state = rmsMatchState();
    if (state == RmsMatchState::completed) matchState.store(RmsMatchState::idle, std::memory_order_release);
}
void ProcessGraph::beginRmsMatch() noexcept
{
    if (rmsMatchState() == RmsMatchState::requested)
    {
        matchResult = {};
        matchResult.metric = requestedMetric.load(std::memory_order_relaxed);
        matchResult.generation = requestedGeneration;
        matchResult.finiteHistory = inputHistory.kind == PreparedInputHistory::Kind::finite;
        matchResult.settleFrames = uint64_t(std::ceil(rate * .5)) + inputHistory.warmupCoverageSamples;
        matchSettleRemaining = matchResult.settleFrames;
        matchCaptureFrames = uint64_t(std::round(rate * (matchResult.metric == MatchMetric::shortTermLoudness ? 3.0 : 1.0)));
        measuredReferenceEnergy = measuredWetEnergy = 0;
        measuredReferenceWeightedEnergy = measuredWetWeightedEnergy = 0;
        matchReferenceWeighting.reset(); matchWetWeighting.reset();
        matchCapturing = true;
        matchState.store(RmsMatchState::measuring, std::memory_order_release);
    }
    if (matchCapturing && (!running.load(std::memory_order_acquire)
        || matchResult.generation != controlGeneration.load(std::memory_order_acquire)
        || requestedControls != matchControls()))
        finishRmsMatch(running.load(std::memory_order_relaxed) ? RmsMatchIssue::changed : RmsMatchIssue::stopped,
                       processedFrames.load(std::memory_order_relaxed));
}
void ProcessGraph::finishRmsMatch(RmsMatchIssue issue, uint64_t frame) noexcept
{
    matchCapturing = false;
    matchResult.completedFrame = frame;
    if (matchResult.measuredFrames != 0)
    {
        matchResult.referenceRms = std::sqrt(measuredReferenceEnergy / (2.0 * double(matchResult.measuredFrames)));
        matchResult.wetRms = std::sqrt(measuredWetEnergy / (2.0 * double(matchResult.measuredFrames)));
        if (matchResult.metric == MatchMetric::shortTermLoudness)
        {
            const double frames = double(matchResult.measuredFrames);
            if (measuredReferenceWeightedEnergy > 0)
                matchResult.referenceLufs = -.691 + 10.0 * std::log10(measuredReferenceWeightedEnergy / frames);
            if (measuredWetWeightedEnergy > 0)
                matchResult.wetLufs = -.691 + 10.0 * std::log10(measuredWetWeightedEnergy / frames);
        }
    }
    if (issue == RmsMatchIssue::none)
    {
        // The output knob scales both monitors equally. Keep the activity
        // threshold independent of that attenuation, while retaining the
        // measured output levels for clipping and headroom checks.
        const auto masterDb = double(requestedControls.lanes[maxLanes].gainDb);
        const double activityFloor = 1e-4 * std::pow(10.0, std::min(0.0, masterDb) / 20.0);
        if (matchResult.generation != controlGeneration.load(std::memory_order_acquire)
            || requestedControls != matchControls()) issue = RmsMatchIssue::changed;
        else if (matchResult.referenceRms < activityFloor || matchResult.wetRms < activityFloor) issue = RmsMatchIssue::silence;
        // This is a safety refusal, not a loudness gate: do not propose a trim
        // from DC or numerically negligible K-weighted energy. Every captured
        // frame contributes to the ungated window and to raw diagnostics.
        else if (matchResult.metric == MatchMetric::shortTermLoudness
                 && (measuredReferenceWeightedEnergy / (2.0 * double(matchResult.measuredFrames)) < activityFloor * activityFloor
                     || measuredWetWeightedEnergy / (2.0 * double(matchResult.measuredFrames)) < activityFloor * activityFloor))
            issue = RmsMatchIssue::silence;
        else
        {
            matchResult.differenceDb = matchResult.metric == MatchMetric::shortTermLoudness
                ? 10.0 * std::log10(measuredWetWeightedEnergy / measuredReferenceWeightedEnergy)
                : 10.0 * std::log10(measuredWetEnergy / measuredReferenceEnergy);
            matchResult.wetTrimDb = float(-std::max(0.0, matchResult.differenceDb));
            matchResult.referenceTrimDb = float(std::min(0.0, matchResult.differenceDb));
            if (!std::isfinite(matchResult.differenceDb)) issue = RmsMatchIssue::nonfinite;
            else if (std::abs(matchResult.differenceDb) > 12.00001) issue = RmsMatchIssue::correctionRange;
            else
            {
                // Allow only numerical tolerance at the boundary; the actual
                // runtime trims always stay in the advertised [-12, 0] range.
                matchResult.wetTrimDb = std::max(-12.0f, matchResult.wetTrimDb);
                matchResult.referenceTrimDb = std::max(-12.0f, matchResult.referenceTrimDb);
                if (matchResult.wetPeak * std::pow(10.0, double(matchResult.wetTrimDb) / 20.0) > std::pow(10.0, -.05)
                    || matchResult.referencePeak * std::pow(10.0, double(matchResult.referenceTrimDb) / 20.0) > std::pow(10.0, -.05))
                    issue = RmsMatchIssue::headroom;
            }
        }
    }
    matchResult.issue = issue;
    matchState.store(RmsMatchState::completed, std::memory_order_release);
}
void ProcessGraph::measureRmsFrame(double referenceEnergy, double wetEnergy, double referencePeakValue,
                                  double wetPeakValue, double referenceWeightedEnergy, double wetWeightedEnergy,
                                  uint64_t frame) noexcept
{
    if (!matchCapturing) return;
    if (matchSettleRemaining > 0) { --matchSettleRemaining; return; }
    measuredReferenceEnergy += referenceEnergy;
    measuredWetEnergy += wetEnergy;
    measuredReferenceWeightedEnergy += referenceWeightedEnergy;
    measuredWetWeightedEnergy += wetWeightedEnergy;
    matchResult.referencePeak = std::max(matchResult.referencePeak, referencePeakValue);
    matchResult.wetPeak = std::max(matchResult.wetPeak, wetPeakValue);
    if (++matchResult.measuredFrames == matchCaptureFrames) finishRmsMatch(RmsMatchIssue::none, frame);
}
void ProcessGraph::addLane()
{
    if (lanes.size() < maxLanes)
        lanes.push_back(std::make_unique<Lane>("BUS " + juce::String(static_cast<int>(lanes.size() + 1))));
}
juce::String ProcessGraph::setOversamplingFactor(int factor)
{
    if (running || prepared || resourcesLive) return "Stop and release before changing full-chain oversampling.";
    if (!validOversamplingFactor(factor)) return "Unsupported full-chain oversampling factor. Choose 1x, 2x, 4x or 8x.";
    if (!supportedInternalRate(rate, factor)) return "Full-chain oversampling exceeds the supported internal sample rate (384 kHz).";
    if (factor != oversamplingFactor) { noteControlChange(); oversamplingFactor = factor; }
    return {};
}
juce::String ProcessGraph::setOutputGuardMode(OutputGuardMode mode)
{
    if (running || prepared || resourcesLive) return "Stop and release before changing output protection mode.";
    if (mode != OutputGuardMode::hardClip && mode != OutputGuardMode::lookahead)
        return "Unsupported output protection mode.";
    if (mode != outputGuardMode) { noteControlChange(); outputGuardMode = mode; }
    return {};
}
juce::String ProcessGraph::prepareOversampling()
{
    filterLatencyInternal = 0;
    if (oversamplingFactor == 1) return {};
    try
    {
        using Oversampler = juce::dsp::Oversampling<float>;
        auto candidate = std::make_unique<Oversampler>(2);
        candidate->clearOversamplingStages();
        const int stages = oversamplingFactor == 2 ? 1 : oversamplingFactor == 4 ? 2 : 3;
        for (int stage = 0; stage < stages; ++stage)
            candidate->addOversamplingStage(Oversampler::filterHalfBandFIREquiripple,
                stage == 0 ? .03f : .10f, -110.0f + 5.0f * float(stage),
                stage == 0 ? .03f : .10f, -100.0f + 5.0f * float(stage));
        // Keep linear-phase FIR. Integer alignment is a real internal-frame
        // delay after the complete graph, rather than a base-rate Thiran stage.
        candidate->setUsingIntegerLatency(false);
        candidate->initProcessing(size_t(maxFrames / oversamplingFactor));
        const double latency = candidate->getLatencyInSamples();
        const double internal = latency * oversamplingFactor;
        if (!std::isfinite(internal) || internal < 0 || internal > maxLatency
            || std::abs(internal - std::round(internal)) > 1e-9
            || candidate->getOversamplingFactor() != size_t(oversamplingFactor))
            return "Full-chain FIR latency cannot be represented by the supported internal frame alignment.";
        filterLatencyInternal = int(std::round(internal));
        candidate->reset();
        oversampler = std::move(candidate);
        return {};
    }
    catch (...) { return "Cannot prepare full-chain oversampling FIR buffers."; }
}
juce::var ProcessGraph::nodeTimingReport() const
{
    if (!nodeTimingEnabled) return {};
    auto* report = new juce::DynamicObject;
    const juce::var retained(report);
    report->setProperty("tickFrequency", juce::String(juce::Time::getHighResolutionTicksPerSecond()));
    report->setProperty("internalSampleRate", internalSampleRate());
    report->setProperty("callCapacityPerNode", int(Slot::CallTiming::capacity));
    report->setProperty("claimLimit", "Optional processBlock wall-time brackets add clock-query overhead. Includes waits/preemption and plugin-internal work, excludes graph mixing/PDC/resampling outside the call. Not CPU time. Calls can split a transport block. Match only complete nested brackets with the same worker and equal positive clock frequency. Missing/truncated/uninvoked records are unknown, not zero cost. Bypassed processors still run.");
    juce::Array<juce::var> nodes;
    const auto addLane = [&](const Lane& lane, int index)
    {
        for (const auto& slot : lane.slots)
        {
            const auto& timing = slot->callTiming;
            auto* node = new juce::DynamicObject;
            node->setProperty("instanceId", slot->instanceId);
            node->setProperty("name", slot->description.name);
            node->setProperty("displayName", slot->customName());
            node->setProperty("lane", index);
            node->setProperty("laneId", lane.instanceId);
            node->setProperty("calls", juce::String(std::to_string(timing.calls)));
            node->setProperty("invalid", juce::String(std::to_string(timing.invalid)));
            node->setProperty("validFrames", juce::String(std::to_string(timing.frames)));
            node->setProperty("totalTicks", juce::String(timing.ticks));
            node->setProperty("maximumTicks", juce::String(timing.maximum));
            node->setProperty("truncated", timing.calls > Slot::CallTiming::capacity);
            juce::Array<juce::var> calls;
            const auto count = juce::jmin<uint64_t>(timing.calls, Slot::CallTiming::capacity);
            for (uint64_t i = timing.calls - count; i < timing.calls; ++i)
            {
                const auto& call = timing.recent[i % Slot::CallTiming::capacity];
                auto* item = new juce::DynamicObject;
                item->setProperty("ordinal", juce::String(std::to_string(i)));
                item->setProperty("beginTicks", juce::String(call.begin));
                item->setProperty("endTicks", juce::String(call.end));
                item->setProperty("frames", call.frames);
                calls.add(juce::var(item));
            }
            node->setProperty("recentCalls", calls);
            nodes.add(juce::var(node));
        }
    };
    for (size_t i = 0; i < lanes.size(); ++i) addLane(*lanes[i], int(i));
    addLane(master, -1);
    report->setProperty("nodes", nodes);
    return retained;
}
juce::String ProcessGraph::prepareLane(Lane &lane, double sr, int block)
{
    lane.work.setSize(2, maxFrames);
    lane.work.clear();
    lane.peak.store(0, std::memory_order_relaxed);
    lane.latency = 0;
    for (auto &slot : lane.slots)
    {
        slot->callTiming = {};
        slot->latencyInPreparedPath = false;
        if (!slot->processor)
        {
            if (slot->offlineExcluded && slot->builtin.isEmpty())
            {
                // A missing provider has no known DSP delay. Preserve its
                // controls, but only the stereo main and host trim execute.
                slot->latency = 0;
                slot->bypassDelay.prepare(0);
                slot->dry.setSize(2, maxFrames);
                slot->dry.clear();
                slot->wetMix.reset(sr, 0.02);
                slot->wetMix.setCurrentAndTargetValue(0);
                slot->nodeGain.reset(sr, 0.02);
                slot->nodeGain.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(slot->nodeGainDb.load()));
                slot->nodePeak.store(0, std::memory_order_relaxed);
                continue;
            }
            return "Missing plugin: " + slot->description.name + ". " + slot->error;
        }
        if (slot->offlineExcluded) return "Only unavailable external machines can be excluded.";
        auto &p = *slot->processor;
        // A previously opted-in instance must not clear a reload by preparing
        // itself again. The stopped snapshot is restored into a fresh instance.
        if (slot->processor.lifecycleRestartPending())
            return "VST3 I/O, reload or latency changed; load a fresh plugin instance before preparation: " + slot->description.name;
        const auto supportedLayout = [&]
        {
            return (!slot->externalSidechain || (slot->builtin.isEmpty() && PluginLibrary::supportsExternalSidechainFormat(slot->description.pluginFormatName)))
                && PluginLibrary::validAudioLayout(p, slot->externalSidechain);
        };
        // Opaque restored state and plugin preparation may change the buses.
        // Reject a mismatched layout before bridging the declared native buses.
        if (!supportedLayout()) return "Plugin audio layout is unsupported after state restore: " + slot->description.name;
        juce::String parameterError;
        const bool lv2 = slot->description.pluginFormatName == "LV2";
        const auto hostValues = lv2 ? captureHostParameters(p, slot->lv2HostValues.get(), parameterError) : juce::var();
        if (parameterError.isNotEmpty()) return parameterError;
        p.setRateAndBufferSizeDetails(sr, block);
        try { p.prepareToPlay(sr, maxFrames); }
        catch (const std::exception& exception)
        { return "Plugin preparation failed: " + slot->description.name + ". " + juce::String(exception.what()); }
        catch (...)
        { return "Plugin preparation failed: " + slot->description.name + ". Unknown plugin exception."; }
        if (slot->processor.lifecycleRestartPending())
            return "VST3 I/O, reload or latency changed during preparation; a fresh plugin instance is required: " + slot->description.name;
        if (!supportedLayout()) return "Plugin audio layout changed during preparation: " + slot->description.name;
        // Initial stopped preparation may legitimately notify the host about
        // its buses. Opt in after that layout is validated, before DSP starts;
        // retain the policy until destruction, including queued release work.
        slot->processor.deferLifecycleRestarts();
        if (slot->processor.lifecycleRestartPending())
            return "VST3 initialization did not settle; a fresh plugin instance is required: " + slot->description.name;
        // Pinned JUCE LV2 recreates its instance in prepare and restores opaque
        // state, which can overwrite port caches. Preserve the latest host edits
        // across that lifecycle before the first processBlock consumes them.
        if (lv2 && (parameterError = applyHostParameters(p, hostValues)).isNotEmpty()) return parameterError;
#if AURA_ENABLE_CLAP
        if (auto *clap = dynamic_cast<ClapPlugin *>(&p); clap && clap->activationFailed())
            return clap->getLastError();
#endif
        if (auto* spectral = dynamic_cast<SpectralProcessor*>(&p); spectral && !spectral->isPrepared())
            return "Spectral Resonance preparation self-test failed.";
        if (auto* color = dynamic_cast<ColorProcessor*>(&p); color && !color->isPrepared())
            return "Harmonic Color preparation failed.";
        if (auto* eq = dynamic_cast<ParametricEqProcessor*>(&p); eq && !eq->isPrepared())
            return eq->phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase
                ? "Linear Parametric EQ preparation failed: " + eq->linearError()
                : "Parametric EQ preparation failed.";
        if (auto* crossfeed = dynamic_cast<CrossfeedProcessor*>(&p); crossfeed && !crossfeed->isPrepared())
            return "Crossfeed preparation failed.";
        if (auto* alignment = dynamic_cast<ChannelAlignmentProcessor*>(&p); alignment && !alignment->isPrepared())
            return "Channel Alignment preparation failed.";
        if (auto* compressor = dynamic_cast<CompressorProcessor*>(&p); compressor && !compressor->isPrepared())
            return "Stereo Compressor preparation failed.";
        if (auto* dynamicEq = dynamic_cast<DynamicEqProcessor*>(&p); dynamicEq && !dynamicEq->isPrepared())
            return "Dynamic EQ preparation failed: frequency must be below 45% of the processing sample rate.";
        if (auto* intuitive = dynamic_cast<IntuitiveProcessor*>(&p); intuitive && !intuitive->isPrepared())
            return "Intuitive Voicing preparation failed.";
        if (auto* tone = dynamic_cast<TransparentToneProcessor*>(&p); tone && !tone->isPrepared())
            return "Transparent Tone preparation failed.";
        if (auto* limiter = dynamic_cast<PeakLimiterProcessor*>(&p); limiter && !limiter->isPrepared())
            return "Peak Limiter preparation failed.";
        if (auto* shelf = dynamic_cast<QShelfProcessor*>(&p); shelf && !shelf->isPrepared())
            return "Q Shelf preparation failed. " + shelf->linearError();
        if (auto* band = dynamic_cast<BandLimitProcessor*>(&p); band && !band->isPrepared())
            return "Band Limit preparation failed.";
        if (auto* field = dynamic_cast<StereoFieldProcessor*>(&p); field && !field->isPrepared())
            return "Stereo Field preparation failed.";
        if (auto* matrix = dynamic_cast<MidSideProcessor*>(&p); matrix && !matrix->isPrepared())
            return "Mid/Side matrix preparation failed.";
        if (auto* meter = dynamic_cast<LoudnessProcessor*>(&p); meter && !meter->isPrepared())
            return "Loudness Meter preparation failed.";
        if (auto* spectrum = dynamic_cast<SpectrumProcessor*>(&p); spectrum && !spectrum->isPrepared())
            return "Spectrum Analyzer preparation failed.";
        if (auto* ir = dynamic_cast<MatrixIrProcessor*>(&p); ir && !ir->isPrepared())
            return "Matrix IR preparation failed: " + juce::String(ir->lastError());
        if (auto* graphic = dynamic_cast<GraphicEqProcessor*>(&p); graphic && !graphic->isPrepared())
            return "Curve EQ preparation failed: " + juce::String(graphic->lastError());
        // Register before reading latency/building PDC, rather than after all
        // slots prepare: a later slot's activation may notify an earlier one.
        matchObservations.push_back(slot->processor.observeParameters(controlGeneration));
        slot->latency = p.getLatencySamples();
        if (slot->latency < 0 || slot->latency > maxLatency || (!explicitRouting && lane.latency > maxLatency - slot->latency))
            return "Plugin latency exceeds the safe PDC limit.";
        if (!explicitRouting) lane.latency += slot->latency;
        slot->bypassDelay.prepare(slot->latency);
        slot->dry.setSize(2, maxFrames);
        slot->dry.clear();
        slot->wetMix.reset(sr, 0.02);
        slot->wetMix.setCurrentAndTargetValue(slot->bypass ? 0.0f : slot->hostMix.load(std::memory_order_relaxed));
        slot->nodeGain.reset(sr, 0.02);
        slot->nodeGain.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(slot->nodeGainDb.load()));
        slot->nodePeak.store(0, std::memory_order_relaxed);
    }
    lane.leftGain.reset(sr, 0.02);
    lane.rightGain.reset(sr, 0.02);
    const float level = lane.mute ? 0.0f : juce::Decibels::decibelsToGain(lane.gainDb.load());
    lane.leftGain.setCurrentAndTargetValue(level * (1.0f - juce::jmax(0.0f, lane.pan.load())));
    lane.rightGain.setCurrentAndTargetValue(level * (1.0f + juce::jmin(0.0f, lane.pan.load())));
    return {};
}
juce::String ProcessGraph::prepare(double sr, int block)
{
    if (running)
        return "Stop the engine before changing its graph.";
    release();
    referenceInput.store(false, std::memory_order_relaxed);
    differenceAudition.store(false, std::memory_order_relaxed);
    const auto validLane = [](const Lane& lane)
    {
        return lane.slots.size() <= maxSlots && std::all_of(lane.slots.begin(), lane.slots.end(),
            [](const auto& slot) { return slot != nullptr; });
    };
    if (lanes.empty() || lanes.size() > maxLanes || !validLane(master)
        || !std::all_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return lane && validLane(*lane); }))
        return "Invalid processing graph topology.";
    const auto validGains = [](const Lane& lane)
    { return std::all_of(lane.slots.begin(), lane.slots.end(), [](const auto& slot)
        { return validEndpointGain(slot->nodeGainDb.load(std::memory_order_relaxed)); }); };
    if (!validEndpointGain(sourceGainDb.load(std::memory_order_relaxed)) || !validGains(master)
        || !std::all_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return validGains(*lane); }))
        return "Invalid machine gain.";
    const auto validMixes = [](const Lane& lane)
    { return std::all_of(lane.slots.begin(), lane.slots.end(), [](const auto& slot)
        { return validHostMix(slot->hostMix.load(std::memory_order_relaxed)); }); };
    if (!validMixes(master) || !std::all_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return validMixes(*lane); }))
        return "Invalid host mix.";
    if (const auto error=validateRoutingConnections(routingConnections());error.isNotEmpty()) return error;
    rate = sr;
    blockSize = block;
    pdcLatency = 0;
    graphLatency = 0;
    if (!std::isfinite(sr) || sr < 8000 || sr > 384000 || block < 1 || block > maxFrames)
        return "Unsupported engine sample rate / buffer.";
    if (!validOversamplingFactor(oversamplingFactor) || !supportedInternalRate(sr, oversamplingFactor))
        return "Full-chain oversampling exceeds the supported internal sample rate (384 kHz).";
    if (const auto error = prepareOversampling(); error.isNotEmpty()) { release(); return error; }
    const double dspRate = internalSampleRate();
    const int dspBlock = internalBlockSize();
    source.setSize(2, maxFrames);
    source.clear();
    sourceGain.reset(sr, 0.02);
    sourceGain.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(sourceGainDb.load()));
    reference.setSize(2, maxFrames);
    reference.clear();
    referenceMix.reset(sr, 0.02);
    referenceMix.setCurrentAndTargetValue(0.0f);
    differenceMix.reset(sr, 0.02);
    differenceMix.setCurrentAndTargetValue(0.0f);
    wetMatchGain.reset(sr, 0.02);
    referenceMatchGain.reset(sr, 0.02);
    wetMatchGain.setCurrentAndTargetValue(1.0f);
    referenceMatchGain.setCurrentAndTargetValue(1.0f);
    midi.ensureSize(65536);
    resourcesLive = true;
    for (auto &lane : lanes)
    {
        auto error = prepareLane(*lane, dspRate, dspBlock);
        if (error.isNotEmpty())
        {
            release();
            return error;
        }
        if (!explicitRouting) graphLatency = juce::jmax(graphLatency, lane->latency);
    }
    for (auto &lane : lanes)
        lane->compensation.prepare(explicitRouting ? 0 : graphLatency - lane->latency);
    auto error = prepareLane(master, dspRate, dspBlock);
    if (error.isNotEmpty())
    {
        release();
        return error;
    }
    if (!explicitRouting) graphLatency += master.latency;
    // Master mixing uses one gain for both channels. Retained pan/solo metadata
    // must not create a temporary pan-derived gain during preparation.
    master.leftGain.reset(sr, 0.02);
    master.leftGain.setCurrentAndTargetValue(
        master.mute ? 0.0f : juce::Decibels::decibelsToGain(master.gainDb.load()));
    error = preparePatch();
    if (error.isNotEmpty()) { release(); return error; }
    for (size_t id = 0; id < patchOwners.size(); ++id)
        if (auto* slot = patchOwners[id].slot)
            slot->latencyInPreparedPath = patch.contributesToOutput(int(id));
    const int combined = filterLatencyInternal + graphLatency;
    const int padding = (oversamplingFactor - combined % oversamplingFactor) % oversamplingFactor;
    oversamplingPadding.prepare(padding);
    pdcLatency = (combined + padding) / oversamplingFactor;
    // Cache strip ancestry while stopped; no graph lookup in the callback.
    preparedAuditionIndices.fill(-1);
    std::vector<int> auditionNodes;
    for (size_t id = 0; id < patchOwners.size(); ++id)
        if (auto* strip = patchOwners[id].strip; strip && patch.contributesToOutput(int(id)))
        {
            patchSoloLanes.push_back(strip);
            if (explicitRouting || strip->outputConnected.load(std::memory_order_relaxed))
                for (size_t lane = 0; lane < lanes.size(); ++lane)
                    if (lanes[lane].get() == strip)
                    {
                        preparedAuditionIndices[lane] = int(auditionNodes.size());
                        auditionNodes.push_back(int(id));
                    }
        }
    error = patch.prepareAuditions(auditionNodes, internalSampleRate());
    if (error.isNotEmpty()) { release(); return error; }
    // Match the first-sample targets to process(). prepareLane initially knows
    // only this lane; solo selection depends on the complete parallel graph.
    bool anySolo = false;
    for (const auto* lane : patchSoloLanes) anySolo |= lane->solo.load();
    for (auto& lane : lanes)
    {
        const float gain = (lane->mute || (anySolo && !lane->solo))
                               ? 0.0f : juce::Decibels::decibelsToGain(lane->gainDb.load());
        const float pan = lane->pan.load();
        lane->leftGain.setCurrentAndTargetValue(gain * (1 - juce::jmax(0.0f, pan)));
        lane->rightGain.setCurrentAndTargetValue(gain * (1 + juce::jmin(0.0f, pan)));
    }
    // Audition aligns to the graph BEFORE the shared final guard. Including
    // its delay here would delay the original reference twice.
    referenceDelay.prepare(pdcLatency);
    if (outputGuardMode == OutputGuardMode::lookahead)
    {
        if (!outputGuard.prepare({-1, 100}, sr)) { release(); return "Cannot prepare output sample protection."; }
        const int guardLatency = int(outputGuard.latencyFrames());
        if (pdcLatency > maxLatency - guardLatency) { release(); return "Output protection exceeds the safe PDC limit."; }
        outputGuardWet.setSize(2, maxFrames); outputGuardWet.clear();
        outputGuardDry.setSize(2, maxFrames); outputGuardDry.clear();
        outputGuardDryDelay.prepare(guardLatency);
        outputGuardMix.reset(sr, .02);
        outputGuardMix.setCurrentAndTargetValue(protection.load(std::memory_order_relaxed) ? 1.0f : 0.0f);
        pdcLatency += guardLatency;
    }
    error = prepareInputHistory();
    if (error.isNotEmpty()) { release(); return error; }
    // Observations were registered per slot before building compensation.
    // Registration/removal is stopped-only; callbacks publish atomic signals.
    audioControls = matchControls();
    audioControlGeneration = controlGeneration.load(std::memory_order_acquire);
    matchReferenceWeighting.prepare(sr); matchWetWeighting.prepare(sr);
    requestedMetric.store(MatchMetric::rms, std::memory_order_relaxed);
    // Do not clear in prepareLane/release: a later preparation stage can fail,
    // and the stopped owner still needs the previous processing diagnosis.
    const auto clearOutputFailures = [](Lane& lane)
    { for (auto& slot : lane.slots) slot->nonFiniteOutput.store(false, std::memory_order_relaxed); };
    for (auto& lane : lanes) clearOutputFailures(*lane);
    clearOutputFailures(master);
    prepared = true;
    matchState.store(RmsMatchState::idle, std::memory_order_release);
    return {};
}
void ProcessGraph::clearDisplayPeaks() noexcept
{
    inputDisplayPeak.reset(); outputDisplayPeak.reset(); sourceDisplayPeak.reset();
    const auto clear = [](Lane& lane) {
        lane.displayPeak.reset(); lane.displayTouched = false;
        for (auto& slot : lane.slots) if (slot) { slot->nodeDisplayPeak.reset(); slot->displayTouched = false; }
    };
    for (auto& lane : lanes) if (lane) clear(*lane);
    clear(master);
}
void ProcessGraph::release()
{
    differenceAudition.store(false, std::memory_order_relaxed);
    auditionLane.store(-1, std::memory_order_release);
    preparedAuditionIndices.fill(-1);
    audioAuditionIndex = -1;
    outputGuard.release();
    outputGuardDryDelay.length = outputGuardDryDelay.position = 0;
    outputGuardMix.setCurrentAndTargetValue(0.0f);
    oversampler.reset();
    filterLatencyInternal = 0;
    graphLatency = 0;
    oversamplingPadding.length = oversamplingPadding.position = 0;
    patch.release();
    patchSoloLanes.clear();
    patchOwners.clear();
    preparedRouteNodes.clear();preparedRouteCables.clear();
    for (auto& handle : matchObservations) if (auto observation = handle.lock()) observation->detach();
    matchObservations.clear();
    noteControlChange();
    matchCapturing = false;
    requestedMetric.store(MatchMetric::rms, std::memory_order_relaxed);
    matchDifferenceDb.store(0, std::memory_order_relaxed);
    processedFrames.store(0, std::memory_order_relaxed);
    matchState.store(RmsMatchState::inactive, std::memory_order_release);
    inputHistory = {};
    sourcePeak.store(0, std::memory_order_relaxed);
    clearDisplayPeaks();
    const auto clearNodePeaks = [](Lane& lane)
    { for (auto& slot : lane.slots) if (slot) slot->nodePeak.store(0, std::memory_order_relaxed); };
    for (auto& lane : lanes) if (lane) clearNodePeaks(*lane);
    clearNodePeaks(master);
    for (auto &lane : lanes) if (lane)
        for (auto &slot : lane->slots)
            if (slot && slot->processor)
                slot->processor->releaseResources();
    for (auto &slot : master.slots)
        if (slot && slot->processor)
            slot->processor->releaseResources();
    prepared = false;
    resourcesLive = false;
}
juce::String ProcessGraph::prepareInputHistory()
{
    bool finite = outputGuardMode != OutputGuardMode::lookahead, overflow = false;
    const auto add = [&](uint64_t a, uint64_t b)
    {
        if (a > std::numeric_limits<uint64_t>::max() - b) { overflow = true; return uint64_t{0}; }
        return a + b;
    };
    const auto publish = [&](uint64_t internal) -> juce::String
    {
        // A linear-phase FIR's complete dependency is twice its group delay.
        // Include both filter wings, graph history and the actual high-rate
        // pad before conservatively converting the dependency to base frames.
        const auto supported = add(add(internal, uint64_t(filterLatencyInternal) * 2), uint64_t(oversamplingPadding.length));
        const auto rounded = add(supported, uint64_t(oversamplingFactor - 1));
        if (overflow) return "Prepared input history exceeds the safe integer limit.";
        // The guard's min and averaged-gain windows cover 2L base frames.
        // Its release is recursive, so coverage never promises convergence.
        const auto total = add(rounded / uint64_t(oversamplingFactor), uint64_t(outputGuard.latencyFrames()) * 2);
        if (overflow) return "Prepared input history exceeds the safe integer limit.";
        inputHistory = {finite ? PreparedInputHistory::Kind::finite : PreparedInputHistory::Kind::unknown,
                        finite ? total : 0, total, rate};
        return {};
    };
    const auto slotHistory = [&](const Slot& slot)
    {
            if (!slot.processor && slot.offlineExcluded && slot.builtin.isEmpty()) return uint64_t(0);
            uint64_t wet = 0;
            if (const auto* ir = dynamic_cast<const MatrixIrProcessor*>(slot.processor.get()))
                wet = ir->preparedInputHistorySamples();
            else if (const auto* graphic = dynamic_cast<const GraphicEqProcessor*>(slot.processor.get()))
                wet = graphic->preparedInputHistorySamples();
            else if (const auto* eq = dynamic_cast<const ParametricEqProcessor*>(slot.processor.get());
                     eq && eq->phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase)
                wet = eq->preparedInputHistorySamples();
            else if (const auto* shelf = dynamic_cast<const QShelfProcessor*>(slot.processor.get()); shelf && shelf->isLinear())
                wet = shelf->preparedInputHistorySamples();
            else if (const auto* alignment = dynamic_cast<const ChannelAlignmentProcessor*>(slot.processor.get()))
                wet = alignment->preparedInputHistorySamples(); // Full ring, including optional fractional FIR support.
            else if (dynamic_cast<const StereoFieldProcessor*>(slot.processor.get()))
                wet = 0; // Memoryless input dependency at stable prepared controls.
            else if (dynamic_cast<const MidSideProcessor*>(slot.processor.get()))
                wet = 0; // Fixed, memoryless matrix; no hidden impulse history.
            else if (dynamic_cast<const LoudnessProcessor*>(slot.processor.get()))
                wet = 0; // Only measurements have history; audible PCM is memoryless.
            else if (dynamic_cast<const SpectrumProcessor*>(slot.processor.get()))
                wet = 0; // Passive observation contributes no audible history.
            else if (const auto* builtin = dynamic_cast<const Builtin*>(slot.processor.get());
                     !builtin || (builtin->type != "Trim" && builtin->type != "Warmth"))
                finite = false;
            return std::max(wet, static_cast<uint64_t>(slot.latency));
    };
    const auto laneHistory = [&](const Lane& lane)
    {
        uint64_t history = 0;
        for (const auto& slot : lane.slots) history=add(history,slotHistory(*slot));
        return history;
    };
    if (explicitRouting)
    {
        std::vector<bool> visited(patchOwners.size(),false);
        std::vector<int> latency(patchOwners.size(),0);
        std::vector<uint64_t> history(patchOwners.size(),0);
        for(size_t done=0;done<preparedRouteNodes.size();++done)
        {
            const PatchGraph::Node* next=nullptr;
            for(const auto& node:preparedRouteNodes)
            {
                if(visited[size_t(node.id)]) continue;
                bool ready=true;
                for(const auto& edge:preparedRouteCables)
                    if(edge.destination==node.id&&!visited[size_t(edge.source)]) {ready=false;break;}
                if(ready){next=&node;break;}
            }
            if(!next) return "Cannot derive prepared patch history.";
            int arrival=0;
            // Every input port participates, including the detector. Excluding
            // port1 would align programme PCM to the wrong clock/history path.
            for(const auto& edge:preparedRouteCables) if(edge.destination==next->id)
                arrival=std::max(arrival,latency[size_t(edge.source)]);
            const auto owner=patchOwners[size_t(next->id)];
            // Preserve full-route strip latency metadata, including unplugged
            // machines. Only audible ancestry determines input dependency.
            if(patch.contributesToOutput(next->id))
            {
                uint64_t incoming=0;
                for(const auto& edge:preparedRouteCables) if(edge.destination==next->id)
                    incoming=std::max(incoming,add(history[size_t(edge.source)],uint64_t(arrival-latency[size_t(edge.source)])));
                history[size_t(next->id)]=add(incoming,owner.slot?slotHistory(*owner.slot):uint64_t(next->latencySamples));
            }
            latency[size_t(next->id)]=arrival+next->latencySamples;
            if(owner.strip) owner.strip->latency=latency[size_t(next->id)];
            visited[size_t(next->id)]=true;
        }
        if(overflow) return "Prepared patch history exceeds the safe integer limit.";
        const auto total=history[size_t(preparedRouteSink)];
        if(latency[size_t(preparedRouteSink)]!=graphLatency||total<uint64_t(graphLatency))
            return "Prepared patch latency/history contract differs from routing.";
        return publish(total);
    }
    uint64_t parallel = 0;
    for (const auto& lane : lanes)
        parallel = std::max(parallel, add(laneHistory(*lane), static_cast<uint64_t>(lane->compensation.length)));
    const auto total = add(parallel, laneHistory(master));
    // The parallel history includes every slot's declared latency and lane
    // compensation; master history also includes every master latency. Thus
    // total >= graphLatency, covering the parallel reference delay without
    // extending the graph's conservative input-history dependency.
    if (overflow) return "Prepared input history exceeds the safe integer limit.";
    return publish(total);
}
juce::String ProcessGraph::preparePatch()
{
    if (explicitRouting) return prepareExplicitPatch();
    std::vector<PatchGraph::Node> nodes;
    std::vector<PatchGraph::Connection> cables;
    patchOwners.clear();
    const auto add = [&](PatchGraph::Kind kind, int latency, Slot* slot = nullptr, Lane* strip = nullptr)
    {
        const int id = int(patchOwners.size());
        nodes.push_back({id, kind, latency, slot && slot->externalSidechain ? 2 : 1});
        patchOwners.push_back({slot, strip});
        return id;
    };
    const auto connect = [&](int from, int to, int port = 0)
    {
        for (int channel = 0; channel < 2; ++channel)
            cables.push_back({from, channel, to, channel, port});
    };
    const int input = add(PatchGraph::Kind::source, 0);
    std::vector<int> strips;
    const int branchLatency = graphLatency - master.latency;
    for (auto& lane : lanes)
    {
        int previous = input;
        for (auto& slot : lane->slots)
        {
            const int next = add(PatchGraph::Kind::processor, slot->latency, slot.get());
            connect(previous, next); previous = next;
        }
        // Retain PDC BEFORE the strip gain: moving smoothing ahead of the
        // alignment delay would change existing automation and PCM behaviour.
        const int strip = add(PatchGraph::Kind::processor, branchLatency - lane->latency,
                              nullptr, lane.get());
        connect(previous, strip); strips.push_back(strip);
    }
    int previous = add(PatchGraph::Kind::mixer, 0);
    for (size_t lane = 0; lane < strips.size(); ++lane)
        connect(strips[lane], previous, int(lane)); // Preserve double-sum order.
    for (auto& slot : master.slots)
    {
        const int next = add(PatchGraph::Kind::processor, slot->latency, slot.get());
        connect(previous, next); previous = next;
    }
    const int output = add(PatchGraph::Kind::sink, 0);
    connect(previous, output);
    const auto error = patch.prepare(nodes, cables, maxFrames, graphLatency);
    if (error.isNotEmpty()) return error;
    if (patch.latencySamples() != graphLatency) return "Compiled routing latency differs from the prepared graph.";
    return {};
}
juce::String ProcessGraph::prepareExplicitPatch()
{
    const auto endpoints=routingEndpoints();
    std::vector<PatchGraph::Node> nodes;std::vector<PatchGraph::Connection> cables;
    if (const auto error=routeDescription(endpoints,explicitConnections,nodes,cables);error.isNotEmpty()) return error;
    patchOwners.assign(endpoints.size()*2,{});
    for(size_t index=0;index<endpoints.size();++index)
    {
        const auto& endpoint=endpoints[index];
        if(endpoint.kind==PatchGraph::Kind::processor)
        {
            auto& lane=endpoint.lane<0?master:*lanes[size_t(endpoint.lane)];
            patchOwners[index*2].slot=lane.slots[size_t(endpoint.slot)].get();
        }
        else if(endpoint.kind==PatchGraph::Kind::mixer&&endpoint.lane>=0)
            patchOwners[index*2+1].strip=lanes[size_t(endpoint.lane)].get();
        else if(endpoint.kind==PatchGraph::Kind::sink) preparedRouteSink=int(index*2);
    }
    for(auto& node:nodes) if(const auto* slot=patchOwners[size_t(node.id)].slot) node.latencySamples=slot->latency;
    // Keep detector ports and cables in the document for explicit restoration,
    // but an excluded machine has no detector. Its ignored key ancestry must
    // not add programme delay or become an audible runtime dependency.
    cables.erase(std::remove_if(cables.begin(), cables.end(), [&](const auto& cable)
    {
        const auto* slot = patchOwners[size_t(cable.destination)].slot;
        return cable.inputPort != 0 && slot && !slot->processor && slot->offlineExcluded;
    }), cables.end());
    const auto error=patch.prepare(nodes,cables,maxFrames);
    if(error.isNotEmpty()) return error;
    graphLatency=patch.latencySamples();
    preparedRouteNodes=std::move(nodes);preparedRouteCables=std::move(cables);
    return {};
}
void ProcessGraph::processPatchNode(void* context, int id, juce::AudioBuffer<float>& view, int n) noexcept
{
    auto& graph = *static_cast<ProcessGraph*>(context);
    const auto owner = graph.patchOwners[size_t(id)];
    if (owner.slot) { owner.slot->displayTouched = true; graph.processSlot(*owner.slot, view, n); return; }
    if (!owner.strip) return;
    auto& lane = *owner.strip; lane.displayTouched = true;
    if (!graph.explicitRouting) lane.compensation.process(view, n);
    const float gain = (lane.mute || (graph.patchAnySolo && !lane.solo))
                         ? 0.0f : juce::Decibels::decibelsToGain(lane.gainDb.load(std::memory_order_relaxed));
    const float pan = lane.pan.load(std::memory_order_relaxed);
    lane.leftGain.setTargetValue(gain * (1 - juce::jmax(0.0f, pan)));
    lane.rightGain.setTargetValue(gain * (1 + juce::jmin(0.0f, pan)));
    const bool connected = graph.explicitRouting || lane.outputConnected.load(std::memory_order_relaxed);
    float meter = 0;
    for (int i = 0; i < n; ++i)
    {
        const float left = view.getSample(0, i) * lane.leftGain.getNextValue();
        const float right = view.getSample(1, i) * lane.rightGain.getNextValue();
        meter = juce::jmax(meter, juce::jmax(std::abs(left), std::abs(right)));
        view.setSample(0, i, connected ? left : 0.0f);
        view.setSample(1, i, connected ? right : 0.0f);
    }
    lane.peak.store(graph.oversamplingFactor == 1 ? meter : juce::jmax(meter, lane.peak.load(std::memory_order_relaxed)),
                    std::memory_order_relaxed);
}
void ProcessGraph::processSlot(Slot& slot, juce::AudioBuffer<float>& view, int n) noexcept
{
    jassert(view.getNumChannels() == (slot.externalSidechain ? 4 : 2));
    if (!slot.processor)
    {
        if (slot.offlineExcluded && slot.builtin.isEmpty())
        {
            slot.nodeGain.setTargetValue(juce::Decibels::decibelsToGain(slot.nodeGainDb.load(std::memory_order_relaxed)));
            float meter = 0;
            for (int i = 0; i < n; ++i)
            {
                const auto gain = slot.nodeGain.getNextValue();
                for (int ch = 0; ch < 2; ++ch)
                {
                    auto value = view.getSample(ch, i);
                    if (gain != 1.0f) value *= gain;
                    if (!std::isfinite(value))
                    { value = 0; nonFiniteSamples.fetch_add(1, std::memory_order_relaxed); matchBlockNonfinite = true; }
                    meter = juce::jmax(meter, std::abs(value));
                    view.setSample(ch, i, value);
                }
            }
            slot.nodePeak.store(oversamplingFactor == 1 ? meter : juce::jmax(meter, slot.nodePeak.load(std::memory_order_relaxed)),
                                std::memory_order_relaxed);
            return;
        }
        view.clear();
        slot.nodePeak.store(0, std::memory_order_relaxed);
        return;
    }
    const auto silenceProgramme = [&]
    {
        for (int ch = 0; ch < 2; ++ch) view.clear(ch, 0, n);
        slot.nodePeak.store(0, std::memory_order_relaxed);
    };
    if (slot.nonFiniteOutput.load(std::memory_order_relaxed))
    {
        matchBlockNonfinite = true;
        silenceProgramme();
        return;
    }
    // The four-channel VST3 view includes detector input2/3. Only programme
    // input0/1 belongs to dry/bypass, output trim, sanitizing and metering.
    // Process even while bypassed, so filters/FFT/IR tails cannot freeze.
    slot.wetMix.setTargetValue(slot.bypass.load(std::memory_order_relaxed) ? 0.0f : slot.hostMix.load(std::memory_order_relaxed));
    const bool fullyWet = !slot.wetMix.isSmoothing() && slot.wetMix.getCurrentValue() == 1.0f;
    // Delayed dry history must advance for the next bypass gesture. Without
    // latency there is no history to keep and a fully wet block needs no copy.
    if (!fullyWet || slot.bypassDelay.length != 0)
    {
        for (int ch = 0; ch < 2; ++ch)
            slot.dry.copyFrom(ch, 0, view, ch, 0, n);
        slot.bypassDelay.process(slot.dry, n);
    }
    if (slot.processor->getTotalNumInputChannels() == 1)
    {
        auto *left = view.getWritePointer(0);
        const auto *right = view.getReadPointer(1);
        // The average of two finite float samples is representable even
        // when their sum would overflow before scaling.
        for (int i = 0; i < n; ++i)
            left[i] = float((double(left[i]) + double(right[i])) * 0.5);
    }
    midi.clear();
    const auto process = [&](juce::AudioBuffer<float>& nativeView)
    {
        if (nodeTimingEnabled)
        {
            const auto begin = juce::Time::getHighResolutionTicks();
            slot.processor->processBlock(nativeView, midi);
            slot.callTiming.record(begin, juce::Time::getHighResolutionTicks(), n);
        }
        else slot.processor->processBlock(nativeView, midi);
    };
    if (slot.externalSidechain && slot.processor->getTotalNumInputChannels() == 3)
    {
        // Patch cables and PDC retain both stereo key legs. Collapse only at
        // this native mono boundary; programme dry and output0/1 stay intact.
        auto* key = view.getWritePointer(2);
        const auto* right = view.getReadPointer(3);
        for (int i = 0; i < n; ++i) key[i] = float(.5 * double(key[i]) + .5 * double(right[i]));
        juce::AudioBuffer<float> nativeView(view.getArrayOfWritePointers(), 3, n);
        process(nativeView);
    }
    else process(view);
    if (slot.processor->getTotalNumOutputChannels() == 1)
        view.copyFrom(1, 0, view, 0, 0, n);
    slot.nodeGain.setTargetValue(juce::Decibels::decibelsToGain(slot.nodeGainDb.load(std::memory_order_relaxed)));
    const bool directWet = fullyWet && !slot.nodeGain.isSmoothing() && slot.nodeGain.getCurrentValue() == 1.0f;
    bool invalidOutput = false;
    float nodeMeter = 0;
    for (int ch = 0; ch < 2; ++ch)
    {
        auto *samples = view.getWritePointer(ch);
        for (int i = 0; i < n; ++i)
            if (!std::isfinite(samples[i]))
            {
                samples[i] = 0;
                nonFiniteSamples.fetch_add(1, std::memory_order_relaxed);
                matchBlockNonfinite = true;
                invalidOutput = true;
            }
            else if (directWet) nodeMeter = juce::jmax(nodeMeter, std::abs(samples[i]));
    }
    if (invalidOutput)
    {
        slot.nonFiniteOutput.store(true, std::memory_order_relaxed);
        // A partially repaired block is not valid programme. Discard before
        // bypass/HOST MIX can conceal the provider failure with healthy dry PCM.
        // The worker observes the latch and never publishes this transport block.
        silenceProgramme();
        return;
    }
    if (!directWet) for (int i = 0; i < n; ++i)
    {
        const auto mix = slot.wetMix.getNextValue();
        const auto gain = slot.nodeGain.getNextValue();
        for (int ch = 0; ch < 2; ++ch)
        {
            const auto wet = view.getSample(ch, i);
            // Exact endpoints must not reconstruct quiet wet PCM through an
            // unrelated dry value, nor evaluate 0 * an overflowing difference.
            // Both inputs are finite; a double convex blend also avoids float
            // overflow/cancellation in the intermediate bypass transition.
            float value = wet;
            if (mix != 1.0f)
            {
                const auto dry = slot.dry.getSample(ch, i);
                value = mix == 0.0f ? dry : float((1.0 - double(mix)) * double(dry) + double(mix) * double(wet));
            }
            // Unity node gain must not introduce another PCM rounding step.
            if (gain != 1.0f)
            {
                value *= gain;
                if (!std::isfinite(value))
                { value = 0; nonFiniteSamples.fetch_add(1, std::memory_order_relaxed); matchBlockNonfinite = true; }
            }
            if (std::isfinite(value)) nodeMeter = juce::jmax(nodeMeter, std::abs(value));
            view.setSample(ch, i, value);
        }
    }
    slot.nodePeak.store(oversamplingFactor == 1 ? nodeMeter : juce::jmax(nodeMeter, slot.nodePeak.load(std::memory_order_relaxed)),
                        std::memory_order_relaxed);
}
void ProcessGraph::processWetGraph(int frames) noexcept
{
    if (oversamplingFactor == 1)
    {
        // Keep the original default PCM arithmetic and callback partition.
        if (!patch.process(source.getArrayOfReadPointers(), master.work.getArrayOfWritePointers(),
                           frames, this, &ProcessGraph::processPatchNode, audioAuditionIndex))
            master.work.clear(0, frames);
        return;
    }
    juce::dsp::AudioBlock<const float> input(source);
    juce::dsp::AudioBlock<float> output(master.work);
    for (const auto& owner : patchOwners)
    {
        if (owner.slot) owner.slot->nodePeak.store(0, std::memory_order_relaxed);
        if (owner.strip) owner.strip->peak.store(0, std::memory_order_relaxed);
    }
    const int capacity = maxFrames / oversamplingFactor;
    for (int offset = 0; offset < frames; offset += capacity)
    {
        const int count = juce::jmin(capacity, frames - offset);
        const auto base = input.getSubBlock(size_t(offset), size_t(count));
        auto high = oversampler->processSamplesUp(base);
        const float* highInput[]{high.getChannelPointer(0), high.getChannelPointer(1)};
        float* highOutput[]{high.getChannelPointer(0), high.getChannelPointer(1)};
        const int internalFrames = count * oversamplingFactor;
        // PatchGraph explicitly supports in-place input/output; its prepared
        // node buffers cache shared fanout before the sink writes this block.
        if (!patch.process(highInput, highOutput, internalFrames, this, &ProcessGraph::processPatchNode, audioAuditionIndex)) high.clear();
        // The stereo external-data AudioBuffer uses JUCE's embedded channel
        // pointers (no allocation). Never resize it in the audio callback.
        juce::AudioBuffer<float> highView(highOutput, 2, internalFrames);
        for (int channel = 0; channel < 2; ++channel)
            for (int sample = 0; sample < internalFrames; ++sample)
                if (!std::isfinite(highOutput[channel][sample]))
                {
                    highOutput[channel][sample] = 0;
                    nonFiniteSamples.fetch_add(1, std::memory_order_relaxed);
                    matchBlockNonfinite = true;
                }
        oversamplingPadding.process(highView, internalFrames);
        auto destination = output.getSubBlock(size_t(offset), size_t(count));
        oversampler->processSamplesDown(destination);
    }
}
void ProcessGraph::process(const float *const *in, int numIn, float *const *out, int numOut, int n) noexcept
{
    juce::ScopedNoDenormals noDenormals;
    if (!prepared || n > maxFrames || n < 1)
    {
        clearDisplayPeaks();
        if (n > maxFrames)
            oversizedBlocks.fetch_add(1, std::memory_order_relaxed);
        for (int ch = 0; ch < numOut; ++ch)
            if (out[ch])
                juce::FloatVectorOperations::clear(out[ch], juce::jmax(0, n));
        return;
    }
    matchBlockNonfinite = matchInputOverloaded = false;
    const int selectedAudition = auditionLane.load(std::memory_order_acquire);
    audioAuditionIndex = selectedAudition >= 0 ? preparedAuditionIndices[size_t(selectedAudition)] : -1;
    const auto controls = matchControls();
    const auto generation = controlGeneration.load(std::memory_order_acquire);
    // Existing public mixer atomics also support direct owners. A visible
    // change between callbacks invalidates applied attenuation even if such an
    // owner forgot noteControlChange(); ABA between callbacks still needs it.
    if (controls != audioControls && generation == audioControlGeneration) noteControlChange();
    audioControls = controls;
    audioControlGeneration = controlGeneration.load(std::memory_order_acquire);
    beginRmsMatch();
    const auto firstFrame = processedFrames.load(std::memory_order_relaxed);
    // The last comparison window can end partway through this callback.
    // Keep the raw-input overload guard through settling and capture, but
    // leave following programme out of the result even in the same block.
    const int rawMatchFrames = matchCapturing
        ? int(std::min(uint64_t(n), matchSettleRemaining + matchCaptureFrames - matchResult.measuredFrames)) : 0;
    float inMeter = 0;
    for (int ch = 0; ch < 2; ++ch)
    {
        auto *samples = source.getWritePointer(ch);
        const auto *input = numIn > 0 ? in[juce::jmin(ch, numIn - 1)] : nullptr;
        for (int i = 0; i < n; ++i)
        {
            float v = input ? input[i] : 0;
            if (!std::isfinite(v))
            {
                v = 0;
                nonFiniteSamples.fetch_add(1, std::memory_order_relaxed);
                matchBlockNonfinite = true;
            }
            else if (i < rawMatchFrames && std::abs(v) > 1.0f) matchInputOverloaded = true;
            samples[i] = v;
            inMeter = juce::jmax(inMeter, std::abs(v));
        }
    }
    inputPeak.store(inMeter, std::memory_order_relaxed);
    for (int ch = 0; ch < 2; ++ch)
        reference.copyFrom(ch, 0, source, ch, 0, n);
    // Keep this delay and the processed graph running at both audition
    // endpoints, so changing the switch never exposes frozen buffers/tails.
    referenceDelay.process(reference, n);
    sourceGain.setTargetValue(juce::Decibels::decibelsToGain(sourceGainDb.load(std::memory_order_relaxed)));
    // Neutral INPUT needs no second PCM pass; the sanitized raw peak is also
    // the post-gain peak. Non-neutral gains advance once per stereo frame.
    float sourceMeter = inMeter;
    if (sourceGain.isSmoothing() || sourceGain.getCurrentValue() != 1.0f)
    {
        sourceMeter = 0;
        for (int i = 0; i < n; ++i)
        {
            const auto gain = sourceGain.getNextValue();
            for (int ch = 0; ch < 2; ++ch)
            {
                float value = source.getSample(ch, i);
                if (gain != 1.0f)
                {
                    value *= gain;
                    if (!std::isfinite(value))
                    { value = 0; nonFiniteSamples.fetch_add(1, std::memory_order_relaxed); matchBlockNonfinite = true; }
                }
                sourceMeter = juce::jmax(sourceMeter, std::abs(value));
                source.setSample(ch, i, value);
            }
        }
    }
    sourcePeak.store(sourceMeter, std::memory_order_relaxed);
    const bool differenceSelected = selectedAudition < 0 && differenceAuditionActive();
    referenceMix.setTargetValue(selectedAudition < 0 && !differenceSelected && referenceInput.load(std::memory_order_relaxed) ? 1.0f : 0.0f);
    differenceMix.setTargetValue(differenceSelected ? 1.0f : 0.0f);
    const bool hasDifference = differenceMix.isSmoothing() || differenceSelected;
    patchAnySolo = false;
    for (const auto* lane : patchSoloLanes) patchAnySolo |= lane->solo.load(std::memory_order_relaxed);
    const auto beginDisplayBlock = [](Lane& lane) {
        lane.displayTouched = false;
        for (auto& slot : lane.slots) if (slot) slot->displayTouched = false;
    };
    for (auto& lane : lanes) if (lane) beginDisplayBlock(*lane);
    beginDisplayBlock(master);
    // The immutable compiled graph is the production wet path. Each plugin on
    // a path to OUTPUT executes once, with cached output for fanout. Silent
    // inputs still advance connected generators/tails; unplugged machines skip.
    processWetGraph(n);
    master.leftGain.setTargetValue(
        master.mute ? 0.0f : juce::Decibels::decibelsToGain(master.gainDb.load(std::memory_order_relaxed)));
    // A hosted plugin may emit a parameter change during patch processing.
    // Resolve trim afterwards so even that block starts returning smoothly
    // to unity rather than applying a stale match for one extra callback.
    const float difference = matchDifferenceTarget();
    wetMatchGain.setTargetValue(difference > 0 ? juce::Decibels::decibelsToGain(-difference) : 1.0f);
    referenceMatchGain.setTargetValue(difference < 0 ? juce::Decibels::decibelsToGain(difference) : 1.0f);
    if (matchCapturing && matchResult.generation != controlGeneration.load(std::memory_order_acquire))
        finishRmsMatch(RmsMatchIssue::changed, firstFrame);
    // Finite intermediate samples can exceed unity in this float graph.
    // Only the raw input and the two monitor signals are full-scale checks.
    if (matchCapturing && (matchBlockNonfinite || matchInputOverloaded))
        finishRmsMatch(matchBlockNonfinite ? RmsMatchIssue::nonfinite : RmsMatchIssue::clipping, firstFrame);
    float meter = 0;
    for (int i = 0; i < n; ++i)
    {
        const float mix = referenceMix.getNextValue();
        const double deltaMix = hasDifference ? std::min(double(differenceMix.getNextValue()), 1.0 - mix) : 0.0;
        const float gain = master.leftGain.getNextValue();
        const float wetTrim = wetMatchGain.getNextValue(), referenceTrim = referenceMatchGain.getNextValue();
        double referenceEnergy = 0, wetEnergy = 0, referencePeakValue = 0, wetPeakValue = 0;
        double referenceWeightedEnergy = 0, wetWeightedEnergy = 0;
        for (int ch = 0; ch < 2; ++ch)
        {
            float sample = master.work.getSample(ch, i);
            float referenceSample = reference.getSample(ch, i);
            if (matchCapturing)
            {
                const float wetValue = sample * gain, referenceValue = referenceSample * gain;
                if (!std::isfinite(wetValue) || !std::isfinite(referenceValue))
                    finishRmsMatch(RmsMatchIssue::nonfinite, firstFrame + uint64_t(i) + 1);
                else if (std::abs(wetValue) > 1.0f || std::abs(referenceValue) > 1.0f)
                    finishRmsMatch(RmsMatchIssue::clipping, firstFrame + uint64_t(i) + 1);
                else
                {
                    referenceEnergy += double(referenceValue) * referenceValue;
                    wetEnergy += double(wetValue) * wetValue;
                    referencePeakValue = std::max(referencePeakValue, std::abs(double(referenceValue)));
                    wetPeakValue = std::max(wetPeakValue, std::abs(double(wetValue)));
                    if (matchResult.metric == MatchMetric::shortTermLoudness)
                    {
                        const double refK = matchReferenceWeighting.process(ch, referenceValue);
                        const double wetK = matchWetWeighting.process(ch, wetValue);
                        referenceWeightedEnergy += refK * refK;
                        wetWeightedEnergy += wetK * wetK;
                        if (!std::isfinite(referenceWeightedEnergy) || !std::isfinite(wetWeightedEnergy))
                            finishRmsMatch(RmsMatchIssue::nonfinite, firstFrame + uint64_t(i) + 1);
                    }
                }
            }
            if (deltaMix > 0.0f)
            {
                // Widen the subtraction, then leave 6 dB of difference headroom.
                // Matching trims apply only to the wet and reference monitors.
                const double delta = (double(sample) - double(referenceSample)) * 0.5;
                sample = float(deltaMix * delta + double(mix) * referenceTrim * referenceSample
                    + (1.0 - mix - deltaMix) * wetTrim * sample);
            }
            else
            {
                if (wetTrim != 1.0f) sample *= wetTrim;
                if (referenceTrim != 1.0f) referenceSample *= referenceTrim;
                // Keep the original processed and reference arithmetic.
                if (mix == 1.0f) sample = referenceSample;
                else if (mix != 0.0f)
                    sample = (1.0f - mix) * sample + mix * referenceSample;
            }
            float v = sample * gain;
            if (!std::isfinite(v))
            {
                v = 0;
                nonFiniteSamples.fetch_add(1, std::memory_order_relaxed);
            }
            meter = juce::jmax(meter, std::abs(v));
            if (std::abs(v) > 1)
                clipped.store(true, std::memory_order_relaxed);
            if (outputGuardMode == OutputGuardMode::lookahead)
            {
                outputGuardWet.setSample(ch, i, v);
                outputGuardDry.setSample(ch, i, v);
            }
            else
            {
                if (protection.load(std::memory_order_relaxed)) v = juce::jlimit(-1.0f, 1.0f, v);
                if (ch < numOut && out[ch]) out[ch][i] = v;
            }
        }
        measureRmsFrame(referenceEnergy, wetEnergy, referencePeakValue, wetPeakValue,
                        referenceWeightedEnergy, wetWeightedEnergy, firstFrame + uint64_t(i) + 1);
    }
    if (outputGuardMode == OutputGuardMode::lookahead)
    {
        // Both histories advance while bypassed. All buffers were allocated
        // stopped; output channels may be null or alias the original input.
        outputGuardDryDelay.process(outputGuardDry, n);
        outputGuard.process(outputGuardWet.getWritePointer(0), outputGuardWet.getWritePointer(1), size_t(n));
        const bool protecting = protection.load(std::memory_order_relaxed);
        outputGuardMix.setTargetValue(protecting ? 1.0f : 0.0f);
        for (int i = 0; i < n; ++i)
        {
            const float mix = outputGuardMix.getNextValue();
            float left = outputGuardDry.getSample(0, i), right = outputGuardDry.getSample(1, i);
            if (mix == 1.0f)
            { left = outputGuardWet.getSample(0, i); right = outputGuardWet.getSample(1, i); }
            else if (mix != 0.0f)
            {
                left = (1.0f - mix) * left + mix * outputGuardWet.getSample(0, i);
                right = (1.0f - mix) * right + mix * outputGuardWet.getSample(1, i);
            }
            // Enabling needs up to 20 ms to reach the -1 dBFS wet path. During
            // that transition retain a linked full-scale emergency cap. This
            // transition can change gain abruptly; OFF deliberately removes it.
            const double peak = std::max(std::abs(double(left)), std::abs(double(right)));
            if (protecting && mix != 1.0f && peak > 1.0)
            {
                const double cap = double(std::nextafter(1.0f, 0.0f)) / peak;
                left = float(double(left) * cap); right = float(double(right) * cap);
            }
            if (numOut > 0 && out[0]) out[0][i] = left;
            if (numOut > 1 && out[1]) out[1][i] = right;
        }
    }
    for (int ch = 2; ch < numOut; ++ch)
        if (out[ch])
            juce::FloatVectorOperations::clear(out[ch], n);
    master.peak.store(meter, std::memory_order_relaxed);
    outputPeak.store(meter, std::memory_order_relaxed);
    // Display-only ballistics advance once per outer callback in base audio
    // time, after any oversampled internal sub-blocks have been combined.
    const float fall = AudioPeakEnvelope::releaseFactor(n, rate);
    inputDisplayPeak.update(inMeter, fall); sourceDisplayPeak.update(sourceMeter, fall);
    outputDisplayPeak.update(meter, fall);
    master.displayTouched = true;
    const auto publish = [fall](Lane& lane) {
        lane.displayPeak.update(lane.displayTouched ? lane.peak.load(std::memory_order_relaxed) : 0.f, fall);
        for (auto& slot : lane.slots) if (slot) {
            if ((!slot->processor && !slot->offlineExcluded) || slot->nonFiniteOutput.load(std::memory_order_relaxed)) slot->nodeDisplayPeak.reset();
            else slot->nodeDisplayPeak.update(slot->displayTouched ? slot->nodePeak.load(std::memory_order_relaxed) : 0.f, fall);
        }
    };
    for (auto& lane : lanes) if (lane) publish(*lane);
    publish(master);
    processedFrames.store(firstFrame + uint64_t(n), std::memory_order_release);
}
void ProcessGraph::stop()
{
    running = false;
    release();
    inputPeak = 0;
    outputPeak = 0;
    master.peak = 0;
    for (auto &lane : lanes)
        if (lane) lane->peak = 0;
}
bool ProcessGraph::hasMissing() const
{
    for (auto &lane : lanes)
        for (auto &s : lane->slots)
            if (!s->processor)
                return true;
    for (auto &s : master.slots)
        if (!s->processor)
            return true;
    return false;
}
bool ProcessGraph::hasBlockingMissing() const
{
    for (const auto& lane : lanes)
        for (const auto& slot : lane->slots)
            if (!slot->processor && !slot->offlineExcluded) return true;
    for (const auto& slot : master.slots)
        if (!slot->processor && !slot->offlineExcluded) return true;
    return false;
}
bool ProcessGraph::needsReprepare() const
{
    auto needs = [this](const Lane &l)
    {
        for (auto &s : l.slots)
            if (s->processor)
            {
                const bool includeLatency = !prepared || s->latencyInPreparedPath;
                if ((includeLatency && s->processor.latencyChangePending())
                    || s->processor.lifecycleRestartPending(includeLatency))
                    return true;
#if AURA_ENABLE_CLAP
                if (auto *p = dynamic_cast<ClapPlugin *>(s->processor.get()); p && p->consumeRestartRequest())
                    return true;
#endif
            }
        return false;
    };
    for (auto &l : lanes)
        if (needs(*l))
            return true;
    return needs(master);
}
bool ProcessGraph::repreparePending() const
{
    auto needs = [this](const Lane& lane)
    {
        for (const auto& slot : lane.slots)
            if (slot->processor)
            {
                // These callers use sticky atomic notifications. VST3 can
                // update JUCE's plain latencySamples on the message thread;
                // LV2 can update it after processing. Only stopped prepare
                // reads the value and rebuilds compensation. A disconnected
                // processor is absent from the render order, so a latency-only
                // notification cannot invalidate the active path.
                const bool includeLatency = !prepared || slot->latencyInPreparedPath;
                if ((includeLatency && slot->processor.latencyChangePending())
                    || slot->processor.lifecycleRestartPending(includeLatency)) return true;
#if AURA_ENABLE_CLAP
                if (auto* clap = dynamic_cast<ClapPlugin*>(slot->processor.get()); clap && clap->restartPending()) return true;
#endif
            }
        return false;
    };
    for (const auto& lane : lanes) if (needs(*lane)) return true;
    return needs(master);
}
bool ProcessGraph::hasPluginFailure() const noexcept
{
    auto failed = [](const Lane &lane) noexcept
    {
        for (const auto& slot : lane.slots)
            if (slot->nonFiniteOutput.load(std::memory_order_relaxed)) return true;
        for (const auto& slot : lane.slots)
            if (const auto* matrix = dynamic_cast<const MidSideProcessor*>(slot->processor.get());
                matrix && matrix->processingFailed()) return true;
        for (const auto& slot : lane.slots)
            if (const auto* compressor = dynamic_cast<const CompressorProcessor*>(slot->processor.get());
                compressor && compressor->processingFailed()) return true;
        for (const auto& slot : lane.slots)
            if (const auto* dynamicEq = dynamic_cast<const DynamicEqProcessor*>(slot->processor.get());
                dynamicEq && dynamicEq->processingFailed()) return true;
        for (const auto& slot : lane.slots)
            if (const auto* intuitive = dynamic_cast<const IntuitiveProcessor*>(slot->processor.get());
                intuitive && intuitive->processingFailed()) return true;
        for (const auto& slot : lane.slots)
            if (const auto* tone = dynamic_cast<const TransparentToneProcessor*>(slot->processor.get());
                tone && tone->processingFailed()) return true;
#if AURA_ENABLE_CLAP
        for (auto &slot : lane.slots)
            if (auto *clap = dynamic_cast<ClapPlugin *>(slot->processor.get());
                clap && clap->activationFailed())
                return true;
#else
        juce::ignoreUnused(lane);
#endif
        return false;
    };
    for (auto &lane : lanes)
        if (failed(*lane)) return true;
    return failed(master);
}
juce::String ProcessGraph::pluginFailure() const
{
    // String construction and display-name reads belong to the stopped owner.
    const auto invalidOutput = [](const Lane& lane) -> juce::String
    {
        for (const auto& slot : lane.slots)
            if (slot->nonFiniteOutput.load(std::memory_order_relaxed))
                return "Plugin returned non-finite programme audio: " + slot->liveDisplayName() + ".";
        return {};
    };
    const auto failedTone = [](const Lane& lane) {
        return std::any_of(lane.slots.begin(),lane.slots.end(),[](const auto& slot) {
            const auto* tone=dynamic_cast<const TransparentToneProcessor*>(slot->processor.get());
            return tone&&tone->processingFailed();
        });
    };
    if(failedTone(master)||std::any_of(lanes.begin(),lanes.end(),[&](const auto& lane){return failedTone(*lane);}))
        return "Transparent tone audio processing failed.";
    const auto failedIntuitive = [](const Lane& lane) {
        return std::any_of(lane.slots.begin(), lane.slots.end(), [](const auto& slot) {
            const auto* intuitive = dynamic_cast<const IntuitiveProcessor*>(slot->processor.get());
            return intuitive && intuitive->processingFailed();
        });
    };
    if (failedIntuitive(master) || std::any_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return failedIntuitive(*lane); }))
        return "Intuitive voicing audio processing failed.";
    // Audio owners use the predicate; only diagnostic callers construct text.
    // Never read CLAP's main-thread mutable diagnostic on the audio thread.
    const auto failedCompressor = [](const Lane& lane) {
        return std::any_of(lane.slots.begin(), lane.slots.end(), [](const auto& slot) {
            const auto* compressor = dynamic_cast<const CompressorProcessor*>(slot->processor.get());
            return compressor && compressor->processingFailed();
        });
    };
    if (failedCompressor(master) || std::any_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return failedCompressor(*lane); }))
        return "Stereo compressor audio processing failed.";
    const auto failedDynamicEq = [](const Lane& lane) {
        return std::any_of(lane.slots.begin(), lane.slots.end(), [](const auto& slot) {
            const auto* dynamicEq = dynamic_cast<const DynamicEqProcessor*>(slot->processor.get());
            return dynamicEq && dynamicEq->processingFailed();
        });
    };
    if (failedDynamicEq(master) || std::any_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return failedDynamicEq(*lane); }))
        return "Dynamic EQ audio processing failed.";
    const auto failedMatrix = [](const Lane& lane) {
        return std::any_of(lane.slots.begin(), lane.slots.end(), [](const auto& slot) {
            const auto* matrix = dynamic_cast<const MidSideProcessor*>(slot->processor.get());
            return matrix && matrix->processingFailed();
        });
    };
    if (failedMatrix(master) || std::any_of(lanes.begin(), lanes.end(), [&](const auto& lane) { return failedMatrix(*lane); }))
        return "Mid/Side matrix audio processing failed.";
    for (const auto& lane : lanes)
        if (auto error = invalidOutput(*lane); error.isNotEmpty()) return error;
    if (auto error = invalidOutput(master); error.isNotEmpty()) return error;
    return hasPluginFailure() ? juce::String("CLAP audio processing or topology failed") : juce::String();
}
namespace
{
juce::var slotJson(Slot& s, juce::String& error)
{
    auto savedInsert = s.sessionRecord.isObject() ? s.sessionRecord.clone() : juce::var(new juce::DynamicObject());
    auto *insert = savedInsert.getDynamicObject();
    insert->setProperty("instanceId", s.instanceId);
    if (!session::validIdentity(s.identity) || !session::validLocator(s.locator))
        error = "Cannot save invalid plugin identity or locator.";
    insert->setProperty("builtin", s.builtin);
    insert->setProperty("sourceBundle", s.sourceBundle);
    if (s.processor || insert->getProperty("description").isVoid())
        insert->setProperty("description", s.description.createXml()->toString());
    insert->setProperty("identity", s.identity.clone());
    insert->setProperty("locator", s.locator.clone());
    insert->setProperty("bypass", s.bypass.load());
    if (s.offlineExcluded || insert->hasProperty("offlineExcluded"))
        insert->setProperty("offlineExcluded", s.offlineExcluded);
    if (s.offlineExcluded && (s.processor || s.builtin.isNotEmpty()))
        error = "Only unavailable external machines can be excluded.";
    if (s.externalSidechain || insert->hasProperty("externalSidechain"))
        insert->setProperty("externalSidechain", s.externalSidechain);
    if (s.externalSidechain && (s.builtin.isNotEmpty() || !PluginLibrary::supportsExternalSidechainFormat(s.identity["format"].toString())))
        error = "External sidechain requires a supported stereo VST3 or CLAP effect.";
    const auto nodeGainDb = s.nodeGainDb.load();
    if (!validEndpointGain(nodeGainDb)) error = "Invalid machine gain.";
    insert->setProperty("nodeGainDb", nodeGainDb);
    const auto hostMix = s.hostMix.load();
    if (!validHostMix(hostMix)) error = "Invalid host mix.";
    if (hostMix != 1.0f || insert->hasProperty("hostMix")) insert->setProperty("hostMix", hostMix);
    juce::MemoryBlock state = s.missingState;
    auto hostParameters = s.hostParameters.clone();
    if (s.processor)
    {
        state.reset(); // A failed provider must never leave historical state.
        if (s.description.pluginFormatName == "LV2")
        {
            hostParameters = captureHostParameters(*s.processor, s.lv2HostValues.get(), error);
        }
        s.processor->getStateInformation(state);
        if (auto* spectral = dynamic_cast<SpectralProcessor*>(s.processor.get());
            spectral && (!spectral->stateSaveSucceeded() || state.getSize() == 0))
            error = "Spectral Resonance state capture failed. Low frequency must be below high frequency.";
        if (auto* color = dynamic_cast<ColorProcessor*>(s.processor.get());
            color && (!color->stateSaveSucceeded() || state.getSize() == 0))
            error = "Harmonic Color state capture failed.";
        if (auto* eq = dynamic_cast<ParametricEqProcessor*>(s.processor.get());
            eq && (!eq->stateSaveSucceeded() || state.getSize() == 0))
            error = eq->phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase
                ? "Linear Parametric EQ state capture failed: requested target is not fully applied. " + eq->linearError()
                : "Parametric EQ state capture failed.";
        if (auto* crossfeed = dynamic_cast<CrossfeedProcessor*>(s.processor.get());
            crossfeed && (!crossfeed->stateSaveSucceeded() || state.getSize() == 0))
            error = "Crossfeed state capture failed.";
        if (auto* alignment = dynamic_cast<ChannelAlignmentProcessor*>(s.processor.get());
            alignment && (!alignment->stateSaveSucceeded() || state.getSize() == 0))
            error = "Channel Alignment state capture failed.";
        if (auto* compressor = dynamic_cast<CompressorProcessor*>(s.processor.get());
            compressor && (!compressor->stateSaveSucceeded() || state.getSize() == 0))
            error = "Stereo Compressor state capture failed.";
        if (auto* dynamicEq = dynamic_cast<DynamicEqProcessor*>(s.processor.get());
            dynamicEq && (!dynamicEq->stateSaveSucceeded() || (state.getSize() != DynamicEqProcessor::stateSize
                && state.getSize() != DynamicEqProcessor::legacyStateSize && state.getSize() != DynamicEqProcessor::detectorStateSize)))
            error = "Dynamic EQ state capture failed.";
        if (auto* intuitive = dynamic_cast<IntuitiveProcessor*>(s.processor.get());
            intuitive && (!intuitive->stateSaveSucceeded() || state.getSize() == 0))
            error = "Intuitive Voicing state capture failed.";
        if (auto* tone = dynamic_cast<TransparentToneProcessor*>(s.processor.get());
            tone && (!tone->stateSaveSucceeded() || state.getSize() != TransparentToneProcessor::stateSize))
            error = "Transparent Tone state capture failed.";
        if (auto* limiter = dynamic_cast<PeakLimiterProcessor*>(s.processor.get());
            limiter && (!limiter->stateSaveSucceeded() || state.getSize() == 0))
            error = "Peak Limiter state capture failed.";
        if (auto* shelf = dynamic_cast<QShelfProcessor*>(s.processor.get()); shelf && (!shelf->stateSaveSucceeded() || state.getSize()==0))
            error = shelf->isLinear() ? "Linear Q Shelf state capture failed: requested target is not fully applied. " + shelf->linearError()
                : "Q Shelf state capture failed.";
        if (auto* band = dynamic_cast<BandLimitProcessor*>(s.processor.get()); band && (!band->stateSaveSucceeded() || state.getSize()==0))
            error = "Band Limit state capture failed.";
        if (auto* field = dynamic_cast<StereoFieldProcessor*>(s.processor.get()); field && (!field->stateSaveSucceeded() || state.getSize()==0))
            error = "Stereo Field state capture failed.";
        if (auto* matrix = dynamic_cast<MidSideProcessor*>(s.processor.get()); matrix && (!matrix->stateSaveSucceeded() || state.getSize()==0))
            error = "Mid/Side matrix state capture failed.";
        if (auto* spectrum = dynamic_cast<SpectrumProcessor*>(s.processor.get()); spectrum && (!spectrum->stateSaveSucceeded() || state.getSize()==0))
            error = "Spectrum Analyzer state capture failed.";
        if (auto* ir = dynamic_cast<MatrixIrProcessor*>(s.processor.get());
            ir && (!ir->stateSaveSucceeded() || state.getSize() == 0))
            error = "Matrix IR state capture failed: " + juce::String(ir->lastError());
        if (auto* graphic = dynamic_cast<GraphicEqProcessor*>(s.processor.get());
            graphic && (!graphic->stateSaveSucceeded() || state.getSize() == 0))
            error = "Curve EQ state capture failed: " + juce::String(graphic->lastError());
        if (auto* graphic = dynamic_cast<GraphicEqProcessor*>(s.processor.get());
            graphic && graphic->stateSaveSucceeded() && (graphic->hasLiveCurveEdits()
                || graphic->unadoptedCurveCancelledOnRelease() || savedInsert["curveEdit"].isObject()))
        {
            auto provenance = savedInsert["curveEdit"].isObject() ? savedInsert["curveEdit"].clone() : juce::var(new juce::DynamicObject());
            auto* record = provenance.getDynamicObject();
            // This outcome belongs to this released run, never to a later
            // provider restored from an older snapshot carrying the warning.
            record->removeProperty("unadoptedOnStop");
            if (graphic->unadoptedCurveCancelledOnRelease()) record->setProperty("unadoptedOnStop", true);
            if (graphic->hasLiveCurveEdits())
            {
                if (!record->hasProperty("originalSourceText"))
                {
                    record->setProperty("originalSourceText", juce::String::fromUTF8(graphic->originalLiveSourceText().c_str()));
                    record->setProperty("originalPhaseMode", int(graphic->phaseMode()));
                }
                record->setProperty("version", 1);
                record->setProperty("phaseMode", GraphicEqDesign::phaseKey(graphic->phaseMode()));
                record->setProperty("pointCount", int(graphic->curve().points.size()));
            }
            insert->setProperty("curveEdit", provenance);
        }
#if AURA_ENABLE_CLAP
        if (auto *clap = dynamic_cast<ClapPlugin *>(s.processor.get());
            clap && clap->getStateSaveError().isNotEmpty())
            error = clap->getStateSaveError();
        if (auto *clap = dynamic_cast<ClapPlugin *>(s.processor.get()); clap && clap->activationFailed())
            error = "CLAP audio processing or topology failed";
#endif
        if ((s.description.pluginFormatName == "LV2" || s.description.pluginFormatName == "VST3")
            && state.getSize() == 0)
            error = s.description.pluginFormatName + " plugin state capture failed: " + s.description.name;
    }
    if (state.getSize() > 8 * 1024 * 1024)
        error = "Plugin state exceeds the 8 MiB session limit.";
    insert->setProperty("state", state.toBase64Encoding());
    if (!hostParameters.isVoid()) insert->setProperty("hostParameters", hostParameters);
    else insert->removeProperty("hostParameters");
    return savedInsert;
}
juce::var laneJson(Lane &lane, juce::String &error, bool branch = true)
{
    auto record = lane.sessionRecord.isObject() ? lane.sessionRecord.clone() : juce::var(new juce::DynamicObject());
    auto *object = record.getDynamicObject();
    object->setProperty("instanceId", lane.instanceId);
    object->setProperty("name", lane.name);
    object->setProperty("gainDb", lane.gainDb.load());
    object->setProperty("pan", lane.pan.load());
    object->setProperty("mute", lane.mute.load());
    object->setProperty("solo", lane.solo.load());
    if (branch) object->setProperty("outputConnected", lane.outputConnected.load());
    juce::Array<juce::var> inserts;
    for (auto &s : lane.slots)
        inserts.add(slotJson(*s, error));
    object->setProperty("slots", juce::var(inserts));
    return record;
}
bool finiteRange(const juce::var &v, double lo, double hi)
{
    if (!v.isDouble() && !v.isInt() && !v.isInt64())
        return false;
    const double x = v;
    return std::isfinite(x) && x >= lo && x <= hi;
}
// Pure document migration, before provider construction. Unknown schema1
// identity/locator fields are retained as legacy extension data, not authority.
juce::String migrateSession(const juce::var& input, juce::var& result)
{
    const int version = session::version(input);
    if (!version) return "Unsupported or damaged session.";
    result = input.clone();
    if (version != 1) return {};
    auto migrateLane = [](juce::var lane) -> juce::String
    {
        auto* slots = lane["slots"].getArray();
        if (!lane.isObject() || !slots) return "Invalid legacy lane.";
        for (auto& slot : *slots)
        {
            if (!slot.isObject() || !slot["builtin"].isString()) return "Invalid legacy slot.";
            if (!slot["identity"].isVoid() || !slot["locator"].isVoid())
            {
                if (!slot["schema1IdentityExtensions"].isVoid()) return "Conflicting legacy identity extensions.";
                auto* extensions = new juce::DynamicObject();
                extensions->setProperty("identity", slot["identity"].clone());
                extensions->setProperty("locator", slot["locator"].clone());
                slot.getDynamicObject()->setProperty("schema1IdentityExtensions", juce::var(extensions));
            }
            const auto builtin = slot["builtin"].toString();
            juce::PluginDescription d;
            if (builtin.isEmpty())
            {
                const auto xml = juce::parseXML(slot["description"].toString());
                if (!xml || !d.loadFromXml(*xml)) return "Invalid legacy plugin description.";
            }
            slot.getDynamicObject()->setProperty("identity", builtin.isNotEmpty()
                ? session::identity("Internal", "builtin", builtin)
                : session::identity(d.pluginFormatName, d.pluginFormatName == "LV2" ? "lv2-uri" : "legacy-juce32",
                    d.pluginFormatName == "LV2" ? d.fileOrIdentifier : juce::String(d.uniqueId)));
            slot.getDynamicObject()->setProperty("locator", session::locator("unknown", d.fileOrIdentifier, slot["sourceBundle"].toString()));
        }
        return {};
    };
    auto* lanes = result["lanes"].getArray();
    if (!lanes || lanes->isEmpty() || lanes->size() > ProcessGraph::maxLanes) return "Invalid legacy lane count.";
    for (auto& lane : *lanes) if (const auto error = migrateLane(lane); error.isNotEmpty()) return error;
    if (const auto error = migrateLane(result["master"]); error.isNotEmpty()) return error;
    result.getDynamicObject()->setProperty("schema", 2);
    if (result["audio"].isVoid())
    {
        auto* audio = new juce::DynamicObject();
        audio->setProperty("backend", ""); audio->setProperty("input", ""); audio->setProperty("output", "");
        audio->setProperty("rate", 48000); audio->setProperty("block", 256);
        result.getDynamicObject()->setProperty("audio", juce::var(audio));
    }
    if (result["deviceBindings"].isVoid())
    {
        auto* binding = new juce::DynamicObject(); binding->setProperty("platform", "unknown");
        binding->setProperty("origin", "schema1"); binding->setProperty("requests", result["audio"].clone());
        result.getDynamicObject()->setProperty("deviceBindings", juce::var(juce::Array<juce::var>{juce::var(binding)}));
    }
    return {};
}
juce::String validateLane(const juce::var &v, bool branch = true)
{
    if (!v.isObject() || !v["name"].isString() || v["name"].toString().length() > 80 ||
        !finiteRange(v["gainDb"], -60, 18) || !finiteRange(v["pan"], -1, 1) || !v["mute"].isBool() ||
        !v["solo"].isBool())
        return "Invalid mixer values.";
    if (const auto error = validateMixerInputRecord(v, branch); error.isNotEmpty()) return error;
    if (branch && v.getDynamicObject()->hasProperty("outputConnected") && !v["outputConnected"].isBool())
        return "Invalid branch output connection.";
    auto *slots = v["slots"].getArray();
    if (!slots || slots->size() > ProcessGraph::maxSlots)
        return "Invalid insert count.";
    for (auto &s : *slots)
    {
        if (!s.isObject() || !s["builtin"].isString() || !s["bypass"].isBool() || !s["state"].isString() ||
            s["state"].toString().length() > 12 * 1024 * 1024)
            return "Invalid plugin state.";
        if (s.getDynamicObject()->hasProperty("nodeGainDb") && !finiteRange(s["nodeGainDb"], -60, 18))
            return "Invalid machine gain.";
        if (s.hasProperty("hostMix") && !finiteRange(s["hostMix"], 0, 1))
            return "Invalid host mix.";
        if (s.hasProperty("externalSidechain") && !s["externalSidechain"].isBool())
            return "Invalid external sidechain setting.";
        if (s.hasProperty("offlineExcluded") && !s["offlineExcluded"].isBool())
            return "Invalid offline machine exclusion setting.";
        auto b = s["builtin"].toString();
        if (bool(s["offlineExcluded"]) && b.isNotEmpty()) return "Built-in machines cannot be excluded.";
        const auto identity = s["identity"];
        if (!session::validIdentity(identity) || !session::validLocator(s["locator"]))
            return "Invalid native plugin identity or platform locator.";
        if (bool(s["externalSidechain"]) && (b.isNotEmpty() || !PluginLibrary::supportsExternalSidechainFormat(identity["format"].toString())))
            return "External sidechain requires a supported stereo VST3 or CLAP effect.";
        if (s["locator"]["sourceBundle"].toString() != s["sourceBundle"].toString()) return "Plugin locator aliases disagree.";
        if (!s["sourceBundle"].isVoid() &&
            (!s["sourceBundle"].isString() || s["sourceBundle"].toString().length() >= 32768))
            return "Invalid plugin source locator.";
        if (b.isNotEmpty() && (identity["format"].toString() != "Internal" || identity["value"].toString() != b
            || identity["kind"].toString() != "builtin" || !identity["builtinVersion"].isInt()
            || int(identity["builtinVersion"]) < 1)) return "Invalid built-in identity.";
        if (b.isEmpty())
        {
            const auto format = identity["format"].toString();
            auto xml = juce::parseXML(s["description"].toString());
            juce::PluginDescription d;
            if (format == "CLAP" || format == "VST3" || format == "LV2")
            {
                if (!xml || !d.loadFromXml(*xml) || d.pluginFormatName != format) return "Invalid plugin description.";
                if (format == "LV2" && s["locator"]["path"].toString() != d.fileOrIdentifier) return "LV2 locator and URI disagree.";
                const auto kind = identity["kind"].toString(), value = identity["value"].toString();
                if (format == "VST3" && kind == "vst3-cid" && !vst3::validCid(value)) return "Invalid VST3 component CID.";
                if ((format == "LV2" && kind == "lv2-uri" && value != d.fileOrIdentifier)
                    || (format == "VST3" && kind == "legacy-juce32" && value != juce::String(d.uniqueId))
                    || (format == "CLAP" && kind == "legacy-juce32" && value != juce::String(d.uniqueId)))
                    return "Plugin identity and legacy description disagree.";
                if (!s["hostParameters"].isVoid() && format != "LV2") return "Host parameter overlay is only valid for LV2.";
            }
        }
        else if (!s["hostParameters"].isVoid()) return "Built-in state cannot contain hosted parameter overlay.";
        if (!s["hostParameters"].isVoid() && identity["format"].toString() == "LV2")
        {
            const auto& overlay = s["hostParameters"]; const auto* values = overlay["values"].getArray(); const auto* ids = overlay["ids"].getArray();
            juce::StringArray identities, edited;
            if (!overlay.isObject() || !values || !ids || ids->size() > 4096 || values->size() > ids->size()) return "Invalid LV2 host parameter count.";
            for (const auto& entry : *ids)
            {
                const auto id = entry.toString();
                if (!entry.isString() || id.isEmpty() || id.length() > 1024 || identities.contains(id)) return "Invalid LV2 host parameter identity.";
                identities.add(id);
            }
            for (const auto& entry : *values)
            {
                const auto id = entry["id"].toString();
                if (!entry.isObject() || !entry["id"].isString() || id.isEmpty() || id.length() > 1024
                    || !identities.contains(id) || edited.contains(id) || !finiteRange(entry["value"], 0, 1)) return "Invalid LV2 host parameter identity or value.";
                edited.add(id);
            }
        }
        juce::MemoryBlock state;
        if (!state.fromBase64Encoding(s["state"].toString()) || state.getSize() > 8 * 1024 * 1024)
            return "Invalid or oversized base64 state.";
    }
    return {};
}
std::unique_ptr<Lane> loadLane(const juce::var &v, PluginLibrary &library, double sr, int block, bool branch = true)
{
    auto lane = std::make_unique<Lane>(v["name"].toString());
    if(v["instanceId"].isString()) lane->instanceId=v["instanceId"].toString();
    lane->sessionRecord = v.clone();
    lane->gainDb = static_cast<float>(v["gainDb"]);
    lane->pan = static_cast<float>(v["pan"]);
    lane->mute = static_cast<bool>(v["mute"]);
    lane->solo = static_cast<bool>(v["solo"]);
    if (branch && v.getDynamicObject()->hasProperty("outputConnected"))
        lane->outputConnected = static_cast<bool>(v["outputConnected"]);
    for (auto &s : *v["slots"].getArray())
    {
        std::unique_ptr<Slot> slot;
        const auto identity = s["identity"], locator = s["locator"];
        const auto format = identity["format"].toString();
        const auto host = locator["platform"].toString();
        const auto isa = locator["architecture"].toString();
        const bool foreign = (host != "unknown" && host != session::platform())
            || (isa.isNotEmpty() && isa != "unknown" && isa != session::architecture());
        const auto builtin = s["builtin"].toString();
        const auto kind = identity["kind"].toString();
        const bool supportedIdentity = (format == "CLAP" && (kind == "clap-id" || kind == "legacy-juce32"))
            || (format == "VST3" && (kind == "legacy-juce32" || kind == "vst3-cid")) || (format == "LV2" && kind == "lv2-uri");
        const bool knownBuiltin = PluginLibrary::findBuiltin(builtin, int(identity["builtinVersion"])) != nullptr;
        if (bool(s["offlineExcluded"]))
        {
            // Persisted exclusion is authoritative even if this provider is
            // now available. Only explicit cancellation/relink may instantiate it.
            slot = std::make_unique<Slot>();
            if (auto xml = juce::parseXML(s["description"].toString())) slot->description.loadFromXml(*xml);
            slot->error = "Offline machine explicitly excluded; state retained.";
        }
        else if ((builtin.isEmpty() && (foreign || !supportedIdentity))
            || (builtin.isNotEmpty() && !knownBuiltin))
        {
            slot = std::make_unique<Slot>(); slot->builtin = builtin;
            slot->description.name = identity["value"].toString(); slot->description.pluginFormatName = format;
            slot->error = "Plugin identity/version or platform is unsupported; state retained.";
        }
        else if (builtin.isNotEmpty())
            slot = library.builtin(s["builtin"].toString());
        else
        {
            juce::PluginDescription desc;
            desc.loadFromXml(*juce::parseXML(s["description"].toString()));
            // The current-platform locator is authoritative for location only.
            desc.fileOrIdentifier = locator["path"].toString();
            const auto nativeId = ((format == "CLAP" && kind == "clap-id") || (format == "VST3" && kind == "vst3-cid"))
                ? identity["value"].toString() : juce::String();
            slot = library.create(desc, sr, block, locator["sourceBundle"].toString(), nativeId, bool(s["externalSidechain"]));
            PluginRecord record(slot->description);
            if (slot->identity["kind"].toString() == "clap-id" || slot->identity["kind"].toString() == "vst3-cid") record.nativeId = slot->identity["value"].toString();
            else if (format == "LV2") record.nativeId = desc.fileOrIdentifier;
            library.remember(record);
        }
        auto retainedIdentity = identity.clone();
        if (slot->processor && kind == "legacy-juce32" && slot->identity.isObject())
            for (const auto& key : {"format", "kind", "value", "builtinVersion"})
                retainedIdentity.getDynamicObject()->setProperty(key, slot->identity[key].clone());
        slot->identity = std::move(retainedIdentity);
        slot->locator = locator.clone();
        slot->sourceBundle = s["sourceBundle"].toString();
        slot->sessionRecord = s.clone();
        if(s["instanceId"].isString()) slot->instanceId=s["instanceId"].toString();
        slot->bypass = static_cast<bool>(s["bypass"]);
        slot->offlineExcluded = bool(s["offlineExcluded"]);
        slot->externalSidechain = bool(s["externalSidechain"]);
        slot->nodeGainDb = s.getDynamicObject()->hasProperty("nodeGainDb") ? float(s["nodeGainDb"]) : 0.0f;
        slot->hostMix = s.hasProperty("hostMix") ? float(s["hostMix"]) : 1.0f;
        slot->missingState.fromBase64Encoding(s["state"].toString());
        slot->hostParameters = s["hostParameters"].clone();
        if (slot->processor && (slot->missingState.getSize()
#if AURA_ENABLE_CLAP
            || dynamic_cast<ClapPlugin*>(slot->processor.get())
#endif
            || dynamic_cast<SpectralProcessor*>(slot->processor.get())
            || dynamic_cast<ColorProcessor*>(slot->processor.get())
            || dynamic_cast<ParametricEqProcessor*>(slot->processor.get())
            || dynamic_cast<CrossfeedProcessor*>(slot->processor.get())
            || dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get())
            || dynamic_cast<PeakLimiterProcessor*>(slot->processor.get())
            || dynamic_cast<CompressorProcessor*>(slot->processor.get())
            || dynamic_cast<DynamicEqProcessor*>(slot->processor.get())
            || dynamic_cast<IntuitiveProcessor*>(slot->processor.get())
            || dynamic_cast<TransparentToneProcessor*>(slot->processor.get())
            || dynamic_cast<QShelfProcessor*>(slot->processor.get())
            || dynamic_cast<StereoFieldProcessor*>(slot->processor.get())
            || dynamic_cast<MidSideProcessor*>(slot->processor.get())
            || dynamic_cast<LoudnessProcessor*>(slot->processor.get())
            || dynamic_cast<SpectrumProcessor*>(slot->processor.get())
            || dynamic_cast<MatrixIrProcessor*>(slot->processor.get())
            || dynamic_cast<GraphicEqProcessor*>(slot->processor.get())))
        {
            slot->processor->setStateInformation(slot->missingState.getData(),
                                                 static_cast<int>(slot->missingState.getSize()));
#if AURA_ENABLE_CLAP
            if (auto *clap = dynamic_cast<ClapPlugin *>(slot->processor.get());
                clap && clap->getLastError().isNotEmpty())
            {
                slot->error = "State restore failed: " + clap->getLastError();
                slot->lv2HostValues.reset();
                slot->processor.reset();
            }
            else
#endif
            if (auto* spectral = dynamic_cast<SpectralProcessor*>(slot->processor.get());
                     spectral && !spectral->stateWasAccepted())
            {
                slot->error = "Spectral Resonance state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* color = dynamic_cast<ColorProcessor*>(slot->processor.get());
                     color && !color->stateWasAccepted())
            {
                slot->error = "Harmonic Color state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* eq = dynamic_cast<ParametricEqProcessor*>(slot->processor.get());
                     eq && !eq->stateWasAccepted())
            {
                slot->error = "Parametric EQ state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* crossfeed = dynamic_cast<CrossfeedProcessor*>(slot->processor.get());
                     crossfeed && !crossfeed->stateWasAccepted())
            {
                slot->error = "Crossfeed state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* ir = dynamic_cast<MatrixIrProcessor*>(slot->processor.get());
                     ir && !ir->stateWasAccepted())
            {
                slot->error = "Matrix IR state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* graphic = dynamic_cast<GraphicEqProcessor*>(slot->processor.get());
                     graphic && !graphic->stateWasAccepted())
            {
                slot->error = "Curve EQ state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* alignment = dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get());
                     alignment && !alignment->stateWasAccepted())
            {
                slot->error = "Channel Alignment state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* compressor = dynamic_cast<CompressorProcessor*>(slot->processor.get());
                     compressor && !compressor->stateWasAccepted())
            {
                slot->error = "Stereo Compressor state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* dynamicEq = dynamic_cast<DynamicEqProcessor*>(slot->processor.get());
                     dynamicEq && !dynamicEq->stateWasAccepted())
            {
                slot->error = "Dynamic EQ state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* intuitive = dynamic_cast<IntuitiveProcessor*>(slot->processor.get());
                     intuitive && !intuitive->stateWasAccepted())
            {
                slot->error = "Intuitive Voicing state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* tone = dynamic_cast<TransparentToneProcessor*>(slot->processor.get());
                     tone && !tone->stateWasAccepted())
            {
                slot->error = "Transparent Tone state restore failed. Original state retained.";
                slot->processor.reset();
            }
            else if (auto* limiter = dynamic_cast<PeakLimiterProcessor*>(slot->processor.get());
                     limiter && !limiter->stateWasAccepted())
            {
                slot->error = "Peak Limiter state restore failed. Original state retained.";
                slot->processor.reset();
            }
        }
        if (auto* shelf = dynamic_cast<QShelfProcessor*>(slot->processor.get()); shelf && !shelf->stateWasAccepted())
        { slot->error = "Q Shelf state restore failed. Original state retained."; slot->processor.reset(); }
        if (auto* band = dynamic_cast<BandLimitProcessor*>(slot->processor.get()); band && !band->stateWasAccepted())
        { slot->error = "Band Limit state restore failed. Original state retained."; slot->processor.reset(); }
        if (auto* field = dynamic_cast<StereoFieldProcessor*>(slot->processor.get()); field && !field->stateWasAccepted())
        { slot->error = "Stereo Field state restore failed. Original state retained."; slot->processor.reset(); }
        if (auto* matrix = dynamic_cast<MidSideProcessor*>(slot->processor.get()); matrix && !matrix->stateWasAccepted())
        { slot->error = "Mid/Side matrix state restore failed. Original state retained."; slot->processor.reset(); }
        if (auto* meter = dynamic_cast<LoudnessProcessor*>(slot->processor.get()); meter && !meter->stateWasAccepted())
        { slot->error = "Loudness Meter state restore failed. Original state retained."; slot->processor.reset(); }
        if (auto* spectrum = dynamic_cast<SpectrumProcessor*>(slot->processor.get()); spectrum && !spectrum->stateWasAccepted())
        { slot->error = "Spectrum Analyzer state restore failed. Original state retained."; slot->processor.reset(); }
        if (slot->processor && slot->hostParameters.isObject())
        {
            const auto failure = applyHostParameters(*slot->processor, slot->hostParameters);
            if (failure.isNotEmpty())
            {
                slot->error = failure + " State retained. Replace or remove this plugin.";
                slot->lv2HostValues.reset();
                slot->processor.reset();
            }
        }
        if (slot->processor && slot->externalSidechain
            && !PluginLibrary::configureAudioLayout(*slot->processor, true))
        {
            slot->error = "Mono/stereo sidechain layout is unsupported after state restore; state retained.";
            slot->processor.reset();
        }
        lane->slots.push_back(std::move(slot));
    }
    return lane;
}
} // namespace
juce::String ProcessGraph::setExternalSidechain(int index, size_t number, bool enabled)
{
    if (running || prepared || resourcesLive) return "Stop and release before changing an external sidechain.";
    auto* lane = index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr;
    if (!lane || number >= lane->slots.size() || !lane->slots[number]) return "Invalid sidechain machine.";
    auto& original = *lane->slots[number];
    if (original.externalSidechain == enabled) return {};
    if (!enabled && explicitRouting)
        for (const auto& route : explicitConnections)
            if (route.destination == original.instanceId && route.inputPort == 1)
                return "Disconnect the external sidechain cables before disabling it. Current machine and wiring retained.";
    if (!original.processor)
    {
        if (enabled) return "Restore the missing effect before enabling its sidechain.";
        original.externalSidechain = false;
        noteControlChange();
        return {};
    }
    if (original.builtin.isNotEmpty() || !PluginLibrary::supportsExternalSidechainFormat(original.description.pluginFormatName))
        return "External sidechain requires a supported stereo VST3 or CLAP effect.";
    try
    {
        // Never change buses on the old instance: a rejected provider bus edit
        // can latch an irreversible I/O restart notification on that instance.
        juce::String error;
        auto record = slotJson(original, error);
        if (error.isNotEmpty()) return error;
        auto identity = record["identity"];
        if (original.description.pluginFormatName == "VST3")
        {
            const auto actual = vst3::instanceCid(*original.processor);
            if (actual.isEmpty() || identity["format"].toString() != "VST3"
                || (identity["kind"].toString() != "legacy-juce32"
                    && (identity["kind"].toString() != "vst3-cid" || !actual.equalsIgnoreCase(identity["value"].toString()))))
                return "Cannot verify this VST3 component identity. Original machine retained.";
            identity.getDynamicObject()->setProperty("kind", "vst3-cid");
            identity.getDynamicObject()->setProperty("value", actual);
            juce::MemoryBlock state;
            state.fromBase64Encoding(record["state"].toString());
            const auto envelope = juce::AudioProcessor::getXmlFromBinary(state.getData(), int(state.getSize()));
            auto* component = envelope ? envelope->getChildByName("IComponent") : nullptr;
            juce::MemoryBlock decoded;
            if (!envelope || !envelope->hasTagName("VST3PluginState") || !component
                || !decoded.fromBase64Encoding(component->getAllSubText()))
                return "Invalid saved VST3 state envelope. Original machine retained.";
            if (auto* controller = envelope->getChildByName("IEditController"); controller
                && !decoded.fromBase64Encoding(controller->getAllSubText()))
                return "Invalid saved VST3 controller state envelope. Original machine retained.";
        }
        else
        {
#if AURA_ENABLE_CLAP
            const auto* clap = dynamic_cast<const ClapPlugin*>(original.processor.get());
            const auto actual = clap ? clap->getNativeId() : juce::String();
            if (actual.isEmpty() || identity["format"].toString() != "CLAP"
                || (identity["kind"].toString() != "legacy-juce32"
                    && (identity["kind"].toString() != "clap-id" || actual != identity["value"].toString())))
                return "Cannot verify this CLAP plugin identity. Original machine retained.";
            identity.getDynamicObject()->setProperty("kind", "clap-id");
            identity.getDynamicObject()->setProperty("value", actual);
            juce::MemoryBlock state;
            if (!state.fromBase64Encoding(record["state"].toString()))
                return "Invalid saved CLAP state encoding. Original machine retained.";
#else
            return "CLAP is unavailable in this build. Original machine retained.";
#endif
        }
        record.getDynamicObject()->setProperty("externalSidechain", enabled);
        Lane holder("Sidechain candidate");
        auto document = laneJson(holder, error);
        document.getDynamicObject()->setProperty("slots", juce::var(juce::Array<juce::var>{record}));
        if (const auto invalid = validateLane(document); invalid.isNotEmpty()) return invalid;
        PluginLibrary library;
        auto restored = loadLane(document, library, internalSampleRate(), internalBlockSize());
        auto& candidate = restored->slots[0];
        if (!candidate->processor) return "Sidechain change failed: " + candidate->error + " Original machine retained.";
        // The opaque host envelope may include its previous bus activation.
        // Reapply the explicit requested host layout only on this fresh instance.
        if (!PluginLibrary::configureAudioLayout(*candidate->processor, enabled, true))
            return "Requested plugin sidechain layout is unsupported. Original machine retained.";
        const auto& before = original.processor->getParameters();
        const auto& after = candidate->processor->getParameters();
        if (before.size() != after.size()) return "Plugin parameter topology changed. Original machine retained.";
        for (int i = 0; i < before.size(); ++i)
        {
            const auto* a = before[i]; const auto* b = after[i];
            const auto* aid = dynamic_cast<const juce::HostedAudioProcessorParameter*>(a);
            const auto* bid = dynamic_cast<const juce::HostedAudioProcessorParameter*>(b);
            if (!a || !b || ((aid || bid) && (!aid || !bid || aid->getParameterID().isEmpty()
                || aid->getParameterID() != bid->getParameterID())))
                return "Plugin parameter identity changed. Original machine retained.";
            const auto av = a->getValue(), bv = b->getValue();
            if (!std::isfinite(av) || !std::isfinite(bv) || av < 0 || av > 1 || bv < 0 || bv > 1
                || std::abs(av - bv) > 1e-4f)
                return "Plugin state did not restore its exposed parameter values. Original machine retained.";
        }
        previewSlotEdit(index, int(number), *candidate, &error);
        if (error.isNotEmpty()) return error;
        noteControlChange();
        lane->slots[number] = std::move(candidate);
        return {};
    }
    catch (...) { return "Cannot change plugin sidechain while preserving state. Original machine and wiring retained."; }
}
juce::String ProcessGraph::duplicateLane(size_t index, PluginLibrary& library)
{
    if (running || prepared || resourcesLive) return "Stop and release the graph before copying a bus.";
    if (index >= lanes.size() || lanes.size() >= size_t(maxLanes)) return "Invalid bus or parallel bus limit reached.";
    try
    {
        juce::String error;
        auto document = captureSession(&error);
        if (error.isNotEmpty()) return error;
        auto record = document["lanes"][int(index)].clone();
        record.getDynamicObject()->setProperty("name", lanes[index]->name.substring(0, 75) + " COPY");
        record.getDynamicObject()->setProperty("mute", true);
        record.getDynamicObject()->setProperty("solo", false);
        record.getDynamicObject()->setProperty("instanceId",juce::Uuid().toString());
        // An explicit copy starts unplugged. The source's resident SUM and its
        // cables continue to belong only to the original channel.
        record.getDynamicObject()->removeProperty("mixerInputId");
        for(auto& slot:*record["slots"].getArray()) slot.getDynamicObject()->setProperty("instanceId",juce::Uuid().toString());
        if (auto invalid = validateLane(record); invalid.isNotEmpty()) return invalid;
        document["lanes"].getArray()->add(record);
        if (juce::JSON::toString(document).getNumBytesAsUTF8() > 32 * 1024 * 1024)
            return "Copied bus would exceed the 32 MiB session limit.";
        auto candidate = loadLane(record, library, internalSampleRate(), internalBlockSize());
        // Missing source slots retain their records. A newly failed restore of
        // a usable source processor rejects the entire candidate, not the source.
        for (size_t n = 0; n < candidate->slots.size(); ++n)
            if (lanes[index]->slots[n]->processor && !candidate->slots[n]->processor)
                return "Cannot copy plugin: " + candidate->slots[n]->error;
        lanes.push_back(std::move(candidate));
        noteControlChange();
        return {};
    }
    catch (const std::exception&)
    { return "Cannot copy bus: plugin state or allocation failed. Original graph retained."; }
    catch (...)
    { return "Cannot copy bus: plugin state failed. Original graph retained."; }
}
juce::String ProcessGraph::duplicateSlot(int sourceLane, size_t sourceSlot, int targetLane, PluginLibrary& library, juce::String* newId)
{
    if (running || prepared || resourcesLive) return "Stop and release the graph before copying a machine.";
    const auto laneAt = [&](int index) -> Lane*
    { return index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr; };
    auto* source = laneAt(sourceLane); auto* target = laneAt(targetLane);
    const bool newStorage = targetLane == machineStorage::newLane && lanes.size() < size_t(maxLanes);
    if (!source || (!target && !newStorage) || sourceSlot >= source->slots.size()) return "Invalid machine copy source or destination.";
    if (target && target->slots.size() >= size_t(maxSlots)) return "Destination already has eight machines. Original graph retained.";
    auto& original = *source->slots[sourceSlot];
    if (!original.processor) return "Restore the missing machine before copying it. Original graph retained.";
    try
    {
        juce::String error;
        auto record = slotJson(original, error);
        if (error.isNotEmpty()) return error;
        if (original.builtin.isEmpty())
        {
            auto identity = record["identity"];
            const auto format = identity["format"].toString(), kind = identity["kind"].toString();
            juce::String actual, qualifiedKind;
            if (format == "VST3") { actual = vst3::instanceCid(*original.processor); qualifiedKind = "vst3-cid"; }
#if AURA_ENABLE_CLAP
            else if (format == "CLAP")
            { if (const auto* clap = dynamic_cast<const ClapPlugin*>(original.processor.get())) actual = clap->getNativeId(); qualifiedKind = "clap-id"; }
#endif
            else if (format == "LV2" && kind == "lv2-uri")
            { actual = original.description.fileOrIdentifier; qualifiedKind = "lv2-uri"; }
            if (actual.isEmpty() || (kind != "legacy-juce32" && (kind != qualifiedKind
                || !(format == "VST3" ? actual.equalsIgnoreCase(identity["value"].toString()) : actual == identity["value"].toString()))))
                return "Cannot verify this machine's complete native identity. Original graph retained.";
            if (kind == "legacy-juce32")
            {
                identity.getDynamicObject()->setProperty("kind", qualifiedKind);
                identity.getDynamicObject()->setProperty("value", actual);
            }
            if (format == "VST3")
            {
                juce::MemoryBlock state; state.fromBase64Encoding(record["state"].toString());
                const auto head = juce::AudioProcessor::getXmlFromBinary(state.getData(), int(state.getSize()));
                auto* component = head ? head->getChildByName("IComponent") : nullptr;
                juce::MemoryBlock decoded;
                if (!head || !head->hasTagName("VST3PluginState") || !component || !decoded.fromBase64Encoding(component->getAllSubText()))
                    return "Invalid saved VST3 state envelope. Original graph retained.";
                if (auto* controller = head->getChildByName("IEditController"); controller && !decoded.fromBase64Encoding(controller->getAllSubText()))
                    return "Invalid saved VST3 controller state envelope. Original graph retained.";
            }
        }
        record.getDynamicObject()->setProperty("instanceId", juce::Uuid().toString());
        Lane holder("Machine copy"); auto document = laneJson(holder, error);
        document.getDynamicObject()->setProperty("slots", juce::var(juce::Array<juce::var>{record}));
        if (auto invalid = validateLane(document); invalid.isNotEmpty()) return invalid;
        auto restored = loadLane(document, library, internalSampleRate(), internalBlockSize());
        if (!restored->slots[0]->processor) return "Cannot copy machine: " + restored->slots[0]->error + " Original graph retained.";
        auto& candidate = restored->slots[0];
        if (original.builtin.isEmpty())
        {
            // VST3's void state restore cannot report a provider's refusal.
            // Verify the public controls before accepting a default fallback;
            // this does not claim equivalence for unexposed opaque state.
            const auto& sourceParameters = original.processor->getParameters();
            const auto& copyParameters = candidate->processor->getParameters();
            if (sourceParameters.size() != copyParameters.size())
                return "Copied plugin parameter count changed during state restore. Original graph retained.";
            for (int index = 0; index < sourceParameters.size(); ++index)
            {
                const auto* sourceParameter = sourceParameters[index]; const auto* copyParameter = copyParameters[index];
                const auto* sourceHosted = dynamic_cast<const juce::HostedAudioProcessorParameter*>(sourceParameter);
                const auto* copyHosted = dynamic_cast<const juce::HostedAudioProcessorParameter*>(copyParameter);
                if ((sourceHosted || copyHosted) && (!sourceHosted || !copyHosted
                    || sourceHosted->getParameterID().isEmpty() || sourceHosted->getParameterID() != copyHosted->getParameterID()))
                    return "Copied plugin parameter identity changed during state restore. Original graph retained.";
                const auto sourceValue = sourceParameter->getValue(), copyValue = copyParameter->getValue();
                if (!std::isfinite(sourceValue) || !std::isfinite(copyValue) || sourceValue < 0 || sourceValue > 1
                    || copyValue < 0 || copyValue > 1 || std::abs(sourceValue - copyValue) > 1e-4f)
                    return "Copied plugin did not restore its exposed parameter values. Original graph retained.";
            }
        }
        // Insertion preview keeps the candidate's fresh ID and accounts for all
        // serialized state, including another embedded IR, before adoption.
        auto prospective = previewSlotEdit(targetLane, -1, *candidate, &error);
        if (error.isNotEmpty()) return error;
        std::vector<RouteConnection> retainedRoutes;
        if (!explicitRouting)
        {
            retainedRoutes = routingConnections();
            if (auto invalid = validateRoutingConnections(retainedRoutes); invalid.isNotEmpty()) return invalid;
            prospective.getDynamicObject()->setProperty("schema", 3);
            prospective.getDynamicObject()->setProperty("routing", writeRoutes(routingRecord, retainedRoutes));
            if (juce::JSON::toString(prospective).getNumBytesAsUTF8() > 32 * 1024 * 1024)
                return "Copied machine would exceed the 32 MiB session limit.";
        }
        // Once the routing transaction succeeds, this reserved unique_ptr move
        // and String output assignment cannot throw or partially adopt a copy.
        const auto id = candidate->instanceId;
        machineStorage::Claim storage(*this, targetLane);
        if (!storage) return "No machine storage available. Original graph retained.";
        target = laneAt(storage.lane());
        target->slots.reserve(target->slots.size() + 1);
        if (!explicitRouting)
            if (auto invalid = setRoutingConnections(retainedRoutes); invalid.isNotEmpty()) return invalid;
        target->slots.push_back(std::move(candidate));
        storage.commit();
        if (newId) *newId = id;
        noteControlChange();
        return {};
    }
    catch (...) { return "Cannot copy machine: plugin state or allocation failed. Original graph retained."; }
}
bool ProcessGraph::canRelink(const Slot& slot, const PluginRecord& candidate)
{
    if (slot.processor || slot.builtin.isNotEmpty() || !session::validIdentity(slot.identity)) return false;
    const auto format = slot.identity["format"].toString(), kind = slot.identity["kind"].toString();
    const auto value = slot.identity["value"].toString();
    if (format != candidate.pluginFormatName) return false;
    if (format == "VST3" && kind == "vst3-cid")
        return vst3::validCid(candidate.nativeId) && value.equalsIgnoreCase(candidate.nativeId);
    if (format == "CLAP" && kind == "clap-id") return value == candidate.nativeId && value.isNotEmpty();
    if (format == "LV2" && kind == "lv2-uri") return value == candidate.fileOrIdentifier && value.isNotEmpty();
    return false;
}
juce::String ProcessGraph::setMissingSlotExcluded(int index, size_t number, bool excluded)
{
    if (running || prepared || resourcesLive) return "Stop and release the graph before changing an offline machine exclusion.";
    auto* lane = index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr;
    if (!lane || number >= lane->slots.size() || !lane->slots[number]) return "Invalid missing plugin slot.";
    auto& slot = *lane->slots[number];
    if (slot.processor || slot.builtin.isNotEmpty()) return "Only unavailable external machines can be excluded.";
    if (slot.offlineExcluded != excluded) { slot.offlineExcluded = excluded; noteControlChange(); }
    return {};
}
juce::String ProcessGraph::relinkSlot(int index, size_t number, const PluginRecord& plugin, PluginLibrary& library)
{
    if (running || prepared || resourcesLive) return "Stop and release the graph before relinking a plugin.";
    auto* lane = index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr;
    if (!lane || number >= lane->slots.size()) return "Invalid missing plugin slot.";
    auto& original = *lane->slots[number];
    if (!canRelink(original, plugin)) return "A matching complete native plugin identity is required. Original slot retained.";
    if (plugin.pluginFormatName == "LV2" && library.sourceBundleFor(plugin).isEmpty())
        return "Import the exact LV2 bundle before relinking. Original slot retained.";
    try
    {
        if (plugin.pluginFormatName == "VST3")
        {
            // JUCE's void restore silently ignores malformed host envelopes.
            // Do not replace retained missing state with a default instance.
            const auto head = juce::AudioProcessor::getXmlFromBinary(original.missingState.getData(), int(original.missingState.getSize()));
            auto* component = head ? head->getChildByName("IComponent") : nullptr;
            juce::MemoryBlock decoded;
            if (!head || !head->hasTagName("VST3PluginState") || !component || !decoded.fromBase64Encoding(component->getAllSubText()))
                return "Invalid saved VST3 state envelope. Original slot retained.";
            if (auto* controller = head->getChildByName("IEditController"); controller && !decoded.fromBase64Encoding(controller->getAllSubText()))
                return "Invalid saved VST3 controller state envelope. Original slot retained.";
        }
        juce::String error;
        auto record = slotJson(original, error);
        if (error.isNotEmpty()) return error;
        auto* object = record.getDynamicObject();
        const auto bundle = library.sourceBundleFor(plugin);
        object->setProperty("description", plugin.createXml()->toString());
        object->setProperty("sourceBundle", bundle);
        auto locator = record["locator"].clone();
        auto current = session::locator(session::platform(), plugin.fileOrIdentifier, bundle);
        for (const auto& key : {"platform", "architecture", "path", "sourceBundle"})
            locator.getDynamicObject()->setProperty(key, current[key]);
        object->setProperty("locator", locator);
        // Relink explicitly opts this candidate back in. Do not modify the
        // retained excluded original unless restore and preview both succeed.
        if (original.offlineExcluded) object->setProperty("offlineExcluded", false);
        Lane holder("Relink candidate"); auto document = laneJson(holder, error);
        document.getDynamicObject()->setProperty("slots", juce::var(juce::Array<juce::var>{record}));
        if (auto invalid = validateLane(document); invalid.isNotEmpty()) return invalid;
        auto restored = loadLane(document, library, internalSampleRate(), internalBlockSize());
        if (!restored->slots[0]->processor) return "Relink failed: " + restored->slots[0]->error + " Original slot retained.";
        // Apply the normal complete-session size contract before adoption.
        previewSlotEdit(index, int(number), *restored->slots[0], &error);
        if (error.isNotEmpty()) return error;
        noteControlChange(); lane->slots[number] = std::move(restored->slots[0]);
        return {};
    }
    catch (...) { return "Relink failed while restoring plugin state. Original slot retained."; }
}
juce::String ProcessGraph::transferSlot(int sourceLane, size_t slot, int targetLane)
{
    if (running || prepared || resourcesLive) return "Stop and release the graph before moving an effect.";
    auto lane = [&](int index) -> Lane*
    { return index == -1 ? &master : index >= 0 && size_t(index) < lanes.size() ? lanes[size_t(index)].get() : nullptr; };
    auto* origin = lane(sourceLane); auto* target = lane(targetLane);
    if (!origin || !target || origin == target || slot >= origin->slots.size()) return "Invalid source effect or destination bus.";
    if (target->slots.size() >= size_t(maxSlots)) return "Destination bus already has eight effects.";
    // Allocate before changing ownership. Afterwards unique_ptr moves/erase
    // cannot allocate, so allocation failure cannot discard the original slot.
    try { target->slots.reserve(target->slots.size() + 1); }
    catch (...) { return "Cannot allocate destination slot. Original graph retained."; }
    noteControlChange();
    target->slots.push_back(std::move(origin->slots[slot]));
    origin->slots.erase(origin->slots.begin() + static_cast<ptrdiff_t>(slot));
    return {};
}
bool ProcessGraph::renameSession(const juce::String& value)
{
    if (running.load(std::memory_order_acquire) || resourcesLive) return false;
    const auto name = value.replaceCharacters("\r\n\t", "   ").trim();
    if (name.isEmpty() || name.length() > 80) return false;
    sessionName = name; return true;
}
juce::var ProcessGraph::session(juce::String *error)
{
    if (running)
    {
        if (error) *error = "Stop the engine before saving plugin state.";
        return {};
    }
    return captureSession(error);
}
juce::var ProcessGraph::previewSlotEdit(int lane, int index, Slot& candidate, juce::String* error)
{
    juce::String failure;
    const bool validLane = lane == -1 || (lane >= 0 && size_t(lane) < lanes.size());
    const auto* target = validLane ? (lane < 0 ? &master : lanes[size_t(lane)].get()) : nullptr;
    const bool newStorage = lane == machineStorage::newLane && index == -1 && lanes.size() < size_t(maxLanes);
    if (running) failure = "Stop the engine before previewing plugin state.";
    else if ((!target && !newStorage) || index < -1 || (index >= 0 && size_t(index) >= target->slots.size())
             || (target && index == -1 && target->slots.size() >= size_t(maxSlots)))
        failure = "Invalid prospective slot target.";
    juce::var result;
    if(failure.isEmpty()&&index>=0) candidate.instanceId=target->slots[size_t(index)]->instanceId;
    if (failure.isEmpty() && index >= 0 && !candidate.externalSidechain && explicitRouting)
        for (const auto& route : explicitConnections)
            if (route.destination == candidate.instanceId && route.inputPort == 1)
                failure = "Disconnect the external sidechain cables before replacing this machine.";
    if (failure.isEmpty()) result = captureSession(&failure);
    if (failure.isEmpty())
    {
        auto replacement = slotJson(candidate, failure);
        if (failure.isEmpty())
        {
            if (newStorage)
            {
                auto storage = machineStorage::makeLane();
                auto record = laneJson(*storage, failure);
                if (failure.isEmpty()) result["lanes"].getArray()->add(record);
            }
            if (failure.isNotEmpty()) { if (error) *error = failure; return {}; }
            auto* slots = (newStorage ? result["lanes"][int(lanes.size())]["slots"]
                : lane < 0 ? result["master"]["slots"] : result["lanes"][lane]["slots"]).getArray();
            if (index < 0) slots->add(replacement); else slots->set(index, replacement);
            if (newStorage && !explicitRouting)
            {
                result.getDynamicObject()->setProperty("schema", 3);
                result.getDynamicObject()->setProperty("routing", writeRoutes(routingRecord, routingConnections()));
            }
            updateSlotFeatures(result);
            if(const auto invalid=documentMachineIds(result,true);invalid.isNotEmpty()) failure=invalid;
            if (juce::JSON::toString(result).getNumBytesAsUTF8() > 32 * 1024 * 1024)
                failure = "Session exceeds the 32 MiB file limit.";
        }
    }
    if (error) *error = failure;
    return failure.isEmpty() ? result : juce::var();
}
juce::var ProcessGraph::workerSession(juce::String *error)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    return captureSession(error);
}
juce::var ProcessGraph::captureSession(juce::String *error)
{
    juce::String failure;
    auto result = sessionRecord.isObject() ? sessionRecord.clone() : juce::var(new juce::DynamicObject());
    auto *object = result.getDynamicObject();
    // Known ephemeral envelopes are not persistent session extensions.
    object->removeProperty("liveCapture");
    object->removeProperty("graphRequest");
    object->setProperty("schema", explicitRouting ? 3 : 2);
    object->setProperty("name", sessionName);
    object->setProperty("protection", protection.load());
    const auto inputGainDb = sourceGainDb.load();
    if (!validEndpointGain(inputGainDb)) failure = "Invalid INPUT gain.";
    auto inputControls = sessionRecord["sourceControls"].isObject() ? sessionRecord["sourceControls"].clone()
        : juce::var(new juce::DynamicObject());
    inputControls.getDynamicObject()->setProperty("gainDb", inputGainDb);
    object->setProperty("sourceControls", inputControls);
    juce::Array<juce::var> buses;
    if (failure.isEmpty())
        for (auto &lane : lanes)
            buses.add(laneJson(*lane, failure));
    object->setProperty("lanes", juce::var(buses));
    if (failure.isEmpty())
        object->setProperty("master", laneJson(master, failure, false));
    if(failure.isEmpty()) failure=documentMachineIds(result,true);
    if (failure.isEmpty() && !explicitRouting && documentHasMixerInput(result))
        failure = "Resident mixer inputs require explicit routing.";
    if(explicitRouting)
    {
        if(failure.isEmpty()) failure=validateRoutingConnections(explicitConnections);
        if(failure.isEmpty()) object->setProperty("routing",writeRoutes(routingRecord,explicitConnections));
    }
    else object->removeProperty("routing");
    auto audioRecord = sessionRecord["audio"].isObject() ? sessionRecord["audio"].clone() : juce::var(new juce::DynamicObject());
    auto *audio = audioRecord.getDynamicObject();
    audio->setProperty("backend", selectedBackend);
    audio->setProperty("input", selectedInput);
    audio->setProperty("output", selectedOutput);
    audio->setProperty("rate", rate);
    audio->setProperty("block", blockSize);
    object->setProperty("audio", audioRecord);
    auto processing = sessionRecord["processing"].isObject() ? sessionRecord["processing"].clone()
        : juce::var(new juce::DynamicObject());
    processing.getDynamicObject()->setProperty("oversampling", oversamplingFactor);
    if (outputGuardMode == OutputGuardMode::lookahead)
        processing.getDynamicObject()->setProperty("outputGuardMode", "lookahead");
    else processing.getDynamicObject()->removeProperty("outputGuardMode");
    object->setProperty("processing", processing);
    juce::Array<juce::var> requiredFeatures;
    if (oversamplingFactor > 1) requiredFeatures.add(oversamplingFeature);
    if (outputGuardMode == OutputGuardMode::lookahead) requiredFeatures.add(outputGuardFeature);
    if (documentHasExternalSidechain(result)) requiredFeatures.add(externalSidechainFeature);
    if (documentHasHostMix(result)) requiredFeatures.add(hostMixFeature);
    if (documentHasOfflineExclusion(result)) requiredFeatures.add(offlineMachineFeature);
    if (documentHasMixerInput(result)) requiredFeatures.add(mixerInputFeature);
    if (!requiredFeatures.isEmpty() || object->hasProperty("requiredFeatures"))
        object->setProperty("requiredFeatures", juce::var(requiredFeatures));
    if (object->getProperty("deviceBindings").isVoid())
    {
        auto* binding = new juce::DynamicObject(); binding->setProperty("platform", session::platform());
        binding->setProperty("origin", "native"); binding->setProperty("requests", audioRecord.clone());
        object->setProperty("deviceBindings", juce::var(juce::Array<juce::var>{juce::var(binding)}));
    }
    if (failure.isEmpty() && juce::JSON::toString(result).getNumBytesAsUTF8() > 32 * 1024 * 1024)
        failure = "Session exceeds the 32 MiB file limit.";
    if (error)
        *error = failure;
    return failure.isEmpty() ? result : juce::var();
}
juce::var ProcessGraph::presentation() const
{
    const auto value = sessionRecord["cabinetPresentation"];
    return value.isObject() ? value.clone() : juce::var(new juce::DynamicObject());
}
bool ProcessGraph::setPresentation(const juce::var& value)
{
    if (!validPresentation(value)) return false;
    if (!sessionRecord.isObject()) sessionRecord = juce::var(new juce::DynamicObject());
    sessionRecord.getDynamicObject()->setProperty("cabinetPresentation", value.clone());
    ++presentationRevision;
    return true;
}
juce::String ProcessGraph::loadSession(const juce::var &input, PluginLibrary &library)
{
    return loadSessionImpl(input, library, nullptr);
}
juce::String ProcessGraph::restoreSession(const juce::var& input, PluginLibrary& library,
                                        const RestoreRequirements& requirements)
{
    if (running || prepared || resourcesLive) return "Stop and release the graph before undoing an edit.";
    try { return loadSessionImpl(input, library, &requirements); }
    catch (...) { return "Cannot restore plugin state or allocate the undo graph. Current graph retained."; }
}
juce::String ProcessGraph::loadSessionImpl(const juce::var &input, PluginLibrary &library,
                                         const RestoreRequirements* requirements)
{
    if (running)
        return "Stop the engine before loading a session.";
    if (juce::JSON::toString(input).getNumBytesAsUTF8() > 32 * 1024 * 1024) return "Oversized session document.";
    juce::var v;
    if (const auto error = migrateSession(input, v); error.isNotEmpty()) return error;
    if (!session::shape(v)) return "Unsupported or damaged session.";
    if (v.getDynamicObject()->hasProperty("sourceControls")
        && (!v["sourceControls"].isObject() || (v["sourceControls"].getDynamicObject()->hasProperty("gainDb")
            && !finiteRange(v["sourceControls"]["gainDb"], -60, 18)))) return "Invalid INPUT controls.";
    if (!v["deviceBindings"].isVoid() && (!v["deviceBindings"].isArray() || v["deviceBindings"].getArray()->size() > 32))
        return "Invalid device binding collection.";
    if (const auto* bindings = v["deviceBindings"].getArray())
        for (const auto& binding : *bindings)
            if (!binding.isObject() || !binding["platform"].isString() || binding["platform"].toString().isEmpty()
                || binding["platform"].toString().length() > 128) return "Invalid device binding platform.";
    int restoredFactor = 1;
    OutputGuardMode restoredGuard = OutputGuardMode::hardClip;
    if (const auto error = readProcessing(v, restoredFactor, restoredGuard); error.isNotEmpty()) return error;
    if ((!v["name"].isVoid() && !v["name"].isString()) ||
        juce::JSON::toString(v).getNumBytesAsUTF8() > 32 * 1024 * 1024)
        return "Invalid or oversized session document.";
    auto *a = v["lanes"].getArray();
    if (!a || a->isEmpty() || a->size() > maxLanes)
        return "Session requires 1–8 lanes.";
    for (auto &lane : *a)
    {
        auto err = validateLane(lane);
        if (err.isNotEmpty())
            return err;
    }
    if (auto err = validateLane(v["master"], false); err.isNotEmpty())
        return err;
    const bool restoredExplicit=session::version(v)==3;
    if(const auto error=documentMachineIds(v,restoredExplicit);error.isNotEmpty()) return error;
    std::vector<RouteConnection> restoredConnections;
    if(restoredExplicit)
    {
        if(const auto error=readRoutes(v["routing"],restoredConnections);error.isNotEmpty()) return error;
        std::vector<PatchGraph::Node> nodes;std::vector<PatchGraph::Connection> cables;
        if(const auto error=routeDescription(documentEndpoints(v),restoredConnections,nodes,cables);error.isNotEmpty()) return error;
        PatchGraph validation;
        if(const auto error=validation.prepare(nodes,cables,1);error.isNotEmpty()) return error;
    }
    else if(!v["routing"].isVoid()) return "Explicit patch routing requires schema3.";
    if (requirements)
    {
        if (requirements->lanes.size() != size_t(a->size())
            || requirements->master.size() != size_t(v["master"]["slots"].getArray()->size()))
            return "Undo slot requirements do not match the saved graph.";
        for (int n = 0; n < a->size(); ++n)
            if (requirements->lanes[size_t(n)].size() != size_t((*a)[n]["slots"].getArray()->size()))
                return "Undo slot requirements do not match the saved graph.";
    }
    auto audio = v["audio"];
    if (!audio.isVoid() && (!audio.isObject() || !audio["backend"].isString() || !audio["input"].isString() ||
                            !audio["output"].isString() || !finiteRange(audio["rate"], 8000, 384000) ||
                            !finiteRange(audio["block"], 1, maxFrames)))
        return "Invalid audio setup.";
    // Constructors must receive this document's internal clock/quantum, not
    // the previous graph's base hints. Validation precedes any provider load.
    const double restoredRate = audio.isObject() ? double(audio["rate"]) : rate;
    const int restoredBlock = audio.isObject() ? int(audio["block"]) : blockSize;
    if (!supportedInternalRate(restoredRate, restoredFactor))
        return "Full-chain oversampling exceeds the supported internal sample rate (384 kHz).";
    const double restoredDspRate = restoredRate * restoredFactor;
    const int restoredDspBlock = juce::jmin(restoredBlock * restoredFactor, maxFrames);
    std::vector<std::unique_ptr<Lane>> replacement;
    for (auto &lane : *a)
        replacement.push_back(loadLane(lane, library, restoredDspRate, restoredDspBlock));
    auto m = loadLane(v["master"], library, restoredDspRate, restoredDspBlock, false);
    if (requirements)
    {
        const auto failure = [](const Lane& lane, const std::vector<bool>& required) -> juce::String
        {
            for (size_t n = 0; n < required.size(); ++n)
                if (required[n] && !lane.slots[n]->processor)
                    return "Cannot restore effect: " + lane.slots[n]->error + " Current graph retained.";
            return {};
        };
        for (size_t n = 0; n < replacement.size(); ++n)
            if (const auto error = failure(*replacement[n], requirements->lanes[n]); error.isNotEmpty()) return error;
        if (const auto error = failure(*m, requirements->master); error.isNotEmpty()) return error;
    }
    auto retained = v.clone();
    retained.getDynamicObject()->removeProperty("liveCapture");
    retained.getDynamicObject()->removeProperty("graphRequest");
    // Finish allocations before releasing/publishing the working graph.
    auto restoredName = v["name"].isString() ? v["name"].toString() : juce::String("Untitled session");
    auto restoredBackend = audio.isObject() ? audio["backend"].toString() : selectedBackend;
    auto restoredInput = audio.isObject() ? audio["input"].toString() : selectedInput;
    auto restoredOutput = audio.isObject() ? audio["output"].toString() : selectedOutput;
    auto restoredRouting=restoredExplicit?v["routing"].clone():juce::var();
    release();
    referenceInput.store(false, std::memory_order_relaxed);
    differenceAudition.store(false, std::memory_order_relaxed);
    lanes = std::move(replacement);
    sessionRecord = std::move(retained);
    ++presentationRevision;
    sourceGainDb = v["sourceControls"].isObject() && v["sourceControls"].getDynamicObject()->hasProperty("gainDb")
        ? float(v["sourceControls"]["gainDb"]) : 0.0f;
    sessionName = std::move(restoredName);
    oversamplingFactor = restoredFactor;
    outputGuardMode = restoredGuard;
    explicitRouting=restoredExplicit;explicitConnections=std::move(restoredConnections);routingRecord=std::move(restoredRouting);
    master.slots = std::move(m->slots);
    master.instanceId=std::move(m->instanceId);
    master.sessionRecord = std::move(m->sessionRecord);
    master.name = std::move(m->name);
    master.gainDb = m->gainDb.load();
    master.pan = m->pan.load();
    master.mute = m->mute.load();
    master.solo = m->solo.load();
    protection = static_cast<bool>(v["protection"]);
    if (audio.isObject())
    {
        selectedBackend = std::move(restoredBackend);
        selectedInput = std::move(restoredInput);
        selectedOutput = std::move(restoredOutput);
        rate = restoredRate;
        blockSize = restoredBlock;
    }
    return {};
}
} // namespace aura
