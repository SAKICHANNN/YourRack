#include "audio/ProcessGraph.h"
#include "audio/PluginLibrary.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace aura
{
namespace
{
class PatchProbe final : public EffectBase
{
  public:
    PatchProbe(int identity, int latency, std::vector<int>& calls)
        : id(identity), latency(latency), calls(calls) { setLatencySamples(latency); }
    const juce::String getName() const override { return "Offline patch adoption probe"; }
    void prepareToPlay(double, int) override { delay.prepare(latency); }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        calls.push_back(id); // Test-only, caller reserves capacity.
        delay.process(buffer, buffer.getNumSamples());
        for (int channel = 0; channel < 2; ++channel)
            for (int i = 0; i < buffer.getNumSamples(); ++i)
                buffer.setSample(channel, i, std::tanh(buffer.getSample(channel, i) * (0.9f + id * .03f)));
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
  private:
    int id, latency;
    std::vector<int>& calls;
    Delay delay;
};
// Provider-independent fixture exercises the real four-channel ProcessGraph
// path, not a VST3 binary or a claim about a third-party detector algorithm.
class SidechainProbe final : public juce::AudioProcessor
{
  public:
    explicit SidechainProbe(bool enabled, int latency = 0, bool monoDetector = false)
        : AudioProcessor(BusesProperties().withInput("Main", juce::AudioChannelSet::stereo(), true)
            .withInput("Detector", monoDetector ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo(), enabled)
            .withOutput("Main", juce::AudioChannelSet::stereo(), true)), delayFrames(latency), monoKey(monoDetector)
    { setLatencySamples(latency); }
    const juce::String getName() const override { return "Offline stereo sidechain fixture"; }
    bool isBusesLayoutSupported(const BusesLayout& b) const override
    { ++layoutQueries; return b.inputBuses.size() == 2 && b.outputBuses.size() == 1
        && b.inputBuses[0] == juce::AudioChannelSet::stereo() && b.outputBuses[0] == juce::AudioChannelSet::stereo()
        && (b.inputBuses[1].isDisabled() || b.inputBuses[1] == (monoKey ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo())); }
    void prepareToPlay(double, int) override { delay.prepare(delayFrames); calls = 0; correctViews = true; }
    void releaseResources() override {}
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        ++calls;
        const bool enabled = getTotalNumInputChannels() > 2;
        correctViews &= buffer.getNumChannels() == (enabled ? (monoKey ? 3 : 4) : 2);
        if (!correctViews) { buffer.clear(); return; }
        for (int channel = 0; channel < 2; ++channel) for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            const auto detector = enabled ? buffer.getSample(monoKey ? 2 : channel + 2, i) : 0.0f;
            if (enabled && monoKey) lastMonoKey = detector;
            buffer.setSample(channel, i, buffer.getSample(channel, i) * (1.0f + detector));
        }
        juce::AudioBuffer<float> main(buffer.getArrayOfWritePointers(), 2, buffer.getNumSamples());
        delay.process(main, buffer.getNumSamples());
        if (enabled) for (int channel = 2; channel < buffer.getNumChannels(); ++channel)
            for (int i = 0; i < buffer.getNumSamples(); ++i) buffer.setSample(channel, i, 64.0f);
    }
    void getStateInformation(juce::MemoryBlock& state) override { state.replaceAll("SCP1", 4); }
    void setStateInformation(const void*, int) override {}
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    bool hasEditor() const override { return false; }
    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    int calls = 0;
    mutable int layoutQueries = 0;
    bool correctViews = true;
    float lastMonoKey = 0;
  private:
    int delayFrames;
    const bool monoKey;
    Delay delay;
};
class SidechainDelay final : public EffectBase
{
  public:
    explicit SidechainDelay(int frames, float keyLeftGain = 1) : length(frames), leftGain(keyLeftGain) { setLatencySamples(frames); }
    const juce::String getName() const override { return "Offline detector path delay"; }
    void prepareToPlay(double, int) override { delay.prepare(length); }
    void processBlock(juce::AudioBuffer<float>& b, juce::MidiBuffer&) override
    { b.applyGain(0, 0, b.getNumSamples(), leftGain); delay.process(b, b.getNumSamples()); }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
  private:
    int length;
    const float leftGain;
    Delay delay;
};
}

juce::var runPatchProductionTests()
{
    juce::Array<juce::var> cases;
    int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* record = new juce::DynamicObject();
        record->setProperty("name", name); record->setProperty("passed", passed);
        cases.add(juce::var(record)); failed += !passed;
    };
    {
        ProcessGraph graph; graph.protection = false;
        auto slot = std::make_unique<Slot>(); slot->description.pluginFormatName = "VST3";
        slot->description.name = "Stereo detector fixture"; slot->externalSidechain = true;
        auto processor = std::make_unique<SidechainProbe>(true, 3); auto* probe = processor.get();
        slot->processor = std::move(processor); const auto id = slot->instanceId;
        graph.lanes[0]->slots.push_back(std::move(slot));
        auto delayed = std::make_unique<Slot>(); delayed->processor = std::make_unique<SidechainDelay>(5);
        const auto delayId = delayed->instanceId; graph.lanes[0]->slots.push_back(std::move(delayed));
        std::vector<ProcessGraph::RouteConnection> routes;
        const auto pair = [&](const juce::String& from, const juce::String& to, int port = 0)
        { for (int ch = 0; ch < 2; ++ch) routes.push_back({from,ch,to,ch,port}); };
        pair(ProcessGraph::inputMachineId,id); pair(ProcessGraph::inputMachineId,delayId);
        pair(delayId,id,1); pair(id,ProcessGraph::outputMachineId);
        bool ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,64).isEmpty();
        check("prepared sidechain mode cannot change underneath the audio graph", ready && !graph.canExternalSidechain(0,0)
            && graph.setExternalSidechain(0,0,false).isNotEmpty() && graph.lanes[0]->slots[0]->externalSidechain
            && graph.routingConnections() == routes);
        juce::AudioBuffer<float> input(2,64), output(2,64);
        for (int i = 0; i < 64; ++i) { input.setSample(0,i,.125f); input.setSample(1,i,-.25f); }
        const auto render = [&] { graph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,64); };
        if (ready) render();
        bool aligned = ready && graph.pdcLatency == 8 && probe->correctViews && probe->calls == 1;
        for (int i = 0; i < 64 && aligned; ++i)
            aligned &= output.getSample(0,i) == (i < 8 ? 0.0f : .140625f)
                && output.getSample(1,i) == (i < 8 ? 0.0f : -.1875f);
        check("external stereo detector changes real main PCM with shared-input PDC", aligned);
        check("opaque detector path preserves conservative history and main-only meters", ready
            && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::unknown
            && graph.preparedInputHistory().warmupCoverageSamples >= 8
            && graph.lanes[0]->slots[0]->nodePeak.load() == .1875f && graph.nonFiniteSamples.load() == 0);
        graph.release(); graph.lanes[0]->slots[0]->bypass = true;
        ready = graph.prepare(48000,64).isEmpty(); if (ready) render();
        bool bypassed = ready && probe->calls == 1;
        for (int i = 0; i < 64 && bypassed; ++i)
            bypassed &= output.getSample(0,i) == (i < 8 ? 0.0f : .125f)
                && output.getSample(1,i) == (i < 8 ? 0.0f : -.25f);
        check("sidechain bypass advances detector but mixes only delayed main stereo", bypassed);
        graph.release(); graph.lanes[0]->slots[0]->bypass = false;
        routes.erase(std::remove_if(routes.begin(),routes.end(),[](const auto& route) { return route.inputPort == 1; }),routes.end());
        ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,64).isEmpty();
        if (ready) render();
        bool silentDetector = ready && graph.pdcLatency == 3 && probe->correctViews;
        for (int i = 0; i < 64 && silentDetector; ++i)
            silentDetector &= output.getSample(0,i) == (i < 3 ? 0.0f : .125f)
                && output.getSample(1,i) == (i < 3 ? 0.0f : -.25f);
        check("unconnected detector is cleared each block and never leaks into output", silentDetector);
        if (ready) render();
        bool clearedAgain = ready;
        for (int i = 0; i < 64 && clearedAgain; ++i)
            clearedAgain &= output.getSample(0,i) == .125f && output.getSample(1,i) == -.25f;
        check("detector scratch overwritten by provider is zeroed on the following block", clearedAgain);
        graph.release();
        routes.clear(); pair(ProcessGraph::inputMachineId,id,1); pair(id,ProcessGraph::outputMachineId);
        ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,64).isEmpty();
        if (ready) render();
        bool detectorOnly = ready;
        for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 64; ++i) detectorOnly &= output.getSample(ch,i) == 0;
        check("detector-only cabling cannot become programme output", detectorOnly);
    }
    {
        ProcessGraph legacy, reference; legacy.protection = reference.protection = false;
        auto slot = std::make_unique<Slot>(); slot->description.pluginFormatName = "VST3";
        auto processor = std::make_unique<SidechainProbe>(false); auto* plainProbe = processor.get();
        slot->processor = std::move(processor);
        legacy.lanes[0]->slots.push_back(std::move(slot));
        const int beforeQuery = plainProbe->layoutQueries;
        check("sidechain button eligibility never invokes a provider bus-support mutation", legacy.canExternalSidechain(0,0)
            && plainProbe->layoutQueries == beforeQuery);
        const bool ready = legacy.prepare(48000,64).isEmpty() && reference.prepare(48000,64).isEmpty();
        juce::AudioBuffer<float> input(2,64), a(2,64), b(2,64);
        for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 64; ++i) input.setSample(ch,i,float(i+ch-32)/256);
        if (ready) { legacy.process(input.getArrayOfReadPointers(),2,a.getArrayOfWritePointers(),2,64);
            reference.process(input.getArrayOfReadPointers(),2,b.getArrayOfWritePointers(),2,64); }
        bool exact = ready;
        for (int ch = 0; ch < 2; ++ch) exact &= std::memcmp(a.getReadPointer(ch),b.getReadPointer(ch),64*sizeof(float)) == 0;
        check("default disabled auxiliary retains old two-channel neutral PCM bitwise", exact);
        SidechainProbe mono(true,0,true);
        check("mono native detector preserves its declared shape within stereo cabling", PluginLibrary::validAudioLayout(mono,true)
            && PluginLibrary::supportsExternalSidechain(mono));
        ProcessGraph unsupported;
        auto bad = std::make_unique<Slot>(); bad->description.pluginFormatName = "VST3"; bad->externalSidechain = true;
        bad->processor = std::make_unique<SidechainProbe>(true,0,true);
        unsupported.lanes[0]->slots.push_back(std::move(bad));
        check("mono sidechain prepares without selecting a stereo native detector", unsupported.prepare(48000,64).isEmpty()
            && unsupported.lanes[0]->slots[0]->externalSidechain
            && unsupported.lanes[0]->slots[0]->processor->getTotalNumInputChannels() == 3);
    }
    {
        for (const float mix : {0.0f, .5f, 1.0f})
        {
            ProcessGraph graph; graph.protection = false;
            auto slot = std::make_unique<Slot>(); slot->description.pluginFormatName = "VST3";
            slot->externalSidechain = true; slot->hostMix = mix;
            auto processor = std::make_unique<SidechainProbe>(true, 3, true); auto* probe = processor.get();
            slot->processor = std::move(processor); const auto id = slot->instanceId;
            graph.lanes[0]->slots.push_back(std::move(slot));
            auto key = std::make_unique<Slot>(); key->processor = std::make_unique<SidechainDelay>(5, 4);
            const auto keyId = key->instanceId; graph.lanes[0]->slots.push_back(std::move(key));
            std::vector<ProcessGraph::RouteConnection> routes;
            for (int ch = 0; ch < 2; ++ch)
            {
                routes.push_back({ProcessGraph::inputMachineId,ch,id,ch,0});
                routes.push_back({ProcessGraph::inputMachineId,ch,keyId,ch,0});
                routes.push_back({keyId,ch,id,ch,1});
                routes.push_back({id,ch,ProcessGraph::outputMachineId,ch,0});
            }
            bool ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,17).isEmpty();
            juce::AudioBuffer<float> input(2,17), output(2,17);
            for (int i = 0; i < 17; ++i) { input.setSample(0,i,.125f); input.setSample(1,i,-.25f); }
            const auto render = [&] { graph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,17); };
            if (ready) render();
            bool exact = ready && graph.pdcLatency == 8 && probe->correctViews && probe->calls == 1 && probe->lastMonoKey == .125f;
            const float left = .125f * (1 + mix * .125f), right = -.25f * (1 + mix * .125f);
            for (int i = 0; i < 17 && exact; ++i)
                exact &= output.getSample(0,i) == (i < 8 ? 0 : left) && output.getSample(1,i) == (i < 8 ? 0 : right);
            check("mono native key averages stereo after PDC with exact dry half wet HOST MIX PCM", exact);
            if (ready) render();
            check("mono detector bridge clears provider-written scratch on each block", ready && probe->lastMonoKey == .125f
                && output.getSample(0,16) == left && output.getSample(1,16) == right && graph.nonFiniteSamples.load() == 0);
            graph.lanes[0]->slots[0]->bypass = true;
            if (ready) for (int block = 0; block < 60; ++block) render();
            check("live mono-key bypass retains native processing and delayed dry after its ramp", ready && probe->calls == 62
                && output.getSample(0,16) == .125f && output.getSample(1,16) == -.25f && probe->correctViews);
            graph.release(); graph.lanes[0]->slots[0]->bypass = false;
            routes.erase(std::remove_if(routes.begin(),routes.end(),[](const auto& edge) { return edge.inputPort == 1; }),routes.end());
            ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,17).isEmpty();
            if (ready) { render(); render(); }
            check("unplugged mono detector returns to zero without retaining provider scratch", ready && graph.pdcLatency == 3
                && probe->lastMonoKey == 0 && output.getSample(0,16) == .125f && output.getSample(1,16) == -.25f);
        }
        ProcessGraph graph; graph.protection = false;
        auto slot = std::make_unique<Slot>(); slot->description.pluginFormatName = "VST3"; slot->externalSidechain = true;
        auto processor = std::make_unique<SidechainProbe>(true,0,true); auto* probe = processor.get();
        slot->processor = std::move(processor); const auto id = slot->instanceId; graph.lanes[0]->slots.push_back(std::move(slot));
        std::vector<ProcessGraph::RouteConnection> routes;
        for (int ch = 0; ch < 2; ++ch) { routes.push_back({ProcessGraph::inputMachineId,ch,id,ch,1}); routes.push_back({id,ch,ProcessGraph::outputMachineId,ch,0}); }
        const bool ready = graph.setRoutingConnections(routes).isEmpty() && graph.prepare(48000,17).isEmpty();
        juce::AudioBuffer<float> input(2,17), output(2,17);
        for (const float polarity : {1.0f, -1.0f})
        {
            for (int i = 0; i < 17; ++i) { input.setSample(0,i,std::numeric_limits<float>::max()); input.setSample(1,i,polarity * std::numeric_limits<float>::max()); }
            if (ready) graph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,17);
            check("mono key averages finite extremes without overflow or detector-only output leakage", ready
                && probe->lastMonoKey == (polarity > 0 ? std::numeric_limits<float>::max() : 0)
                && output.getMagnitude(0,17) == 0 && graph.nonFiniteSamples.load() == 0);
        }
    }
    {
        ProcessGraph plain, measured;
        std::vector<int> plainCalls, measuredCalls;
        plainCalls.reserve(64); measuredCalls.reserve(64);
        const auto populate = [](ProcessGraph& graph, std::vector<int>& calls)
        {
            graph.addLane(); graph.protection = false;
            auto slot = std::make_unique<Slot>();
            slot->description.name = "Timing probe";
            slot->processor = std::make_unique<PatchProbe>(1, 7, calls);
            graph.lanes[0]->slots.push_back(std::move(slot));
        };
        populate(plain, plainCalls); populate(measured, measuredCalls);
        measured.setNodeTimingEnabled(true);
        const bool ready = plain.prepare(48000, 64).isEmpty() && measured.prepare(48000, 64).isEmpty();
        check("optional node timing graphs prepare", ready);
        bool identical = ready;
        juce::AudioBuffer<float> input(2,64), a(2,64), b(2,64);
        if (ready) for (int block = 0; block < 40; ++block)
        {
            for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 64; ++i)
                input.setSample(ch, i, .01f * std::sin(float(block * 64 + i + ch) * .1f));
            plain.process(input.getArrayOfReadPointers(), 2, a.getArrayOfWritePointers(), 2, 64);
            measured.process(input.getArrayOfReadPointers(), 2, b.getArrayOfWritePointers(), 2, 64);
            for (int ch = 0; ch < 2; ++ch)
                identical &= std::memcmp(a.getReadPointer(ch), b.getReadPointer(ch), 64 * sizeof(float)) == 0;
        }
        check("node timing preserves complete PCM and invocation order", identical && plainCalls == measuredCalls);
        check("default node timing does not collect or serialize", plain.nodeTimingReport().isVoid()
            && plain.lanes[0]->slots[0]->callTiming.calls == 0);
        const auto report = measured.nodeTimingReport();
        const auto node = report["nodes"][0];
        bool valid = node["calls"].toString() == "40" && node["invalid"].toString() == "0"
            && bool(node["truncated"]) && node["recentCalls"].size() == 32
            && node["recentCalls"][0]["ordinal"].toString() == "8";
        for (const auto& call : *node["recentCalls"].getArray())
            valid &= call["beginTicks"].toString().getLargeIntValue() > 0
                && call["endTicks"].toString().getLargeIntValue() >= call["beginTicks"].toString().getLargeIntValue()
                && int(call["frames"]) == 64;
        check("node timing retains bounded chronological valid calls", ready && valid);
        measured.release();
        check("reprepare clears previous node measurements", measured.prepare(48000,64).isEmpty()
            && measured.nodeTimingReport()["nodes"][0]["calls"].toString() == "0");
    }
    // Legacy wet-path oracle from a76d3da: copied arithmetic and iteration
    // order, using the unchanged single-slot body. Monitor/reference matching
    // remain covered by the existing independent analytic engine suites.
    const auto legacy = [](ProcessGraph& graph, const juce::AudioBuffer<float>& input,
                           juce::AudioBuffer<float>& output, int n)
    {
        juce::ScopedNoDenormals noDenormals;
        juce::AudioBuffer<double> sum(2, n); sum.clear(); // Offline oracle only.
        bool anySolo = false;
        for (const auto& lane : graph.lanes) anySolo |= lane->solo.load();
        for (auto& lane : graph.lanes)
        {
            for (int channel = 0; channel < 2; ++channel)
                lane->work.copyFrom(channel, 0, input, channel, 0, n);
            juce::AudioBuffer<float> view(lane->work.getArrayOfWritePointers(), 2, n);
            for (auto& slot : lane->slots) graph.processSlot(*slot, view, n);
            lane->compensation.process(lane->work, n);
            const float gain = lane->mute || (anySolo && !lane->solo)
                                 ? 0.f : juce::Decibels::decibelsToGain(lane->gainDb.load());
            const float pan = lane->pan.load();
            lane->leftGain.setTargetValue(gain * (1 - juce::jmax(0.f, pan)));
            lane->rightGain.setTargetValue(gain * (1 + juce::jmin(0.f, pan)));
            const bool connected = lane->outputConnected.load();
            float peak = 0;
            for (int i = 0; i < n; ++i)
            {
                const float left = lane->work.getSample(0, i) * lane->leftGain.getNextValue();
                const float right = lane->work.getSample(1, i) * lane->rightGain.getNextValue();
                if (connected) { sum.addSample(0, i, double(left)); sum.addSample(1, i, double(right)); }
                peak = juce::jmax(peak, juce::jmax(std::abs(left), std::abs(right)));
            }
            lane->peak = peak;
        }
        for (int channel = 0; channel < 2; ++channel)
            for (int i = 0; i < n; ++i) graph.master.work.setSample(channel, i, float(sum.getSample(channel, i)));
        juce::AudioBuffer<float> master(graph.master.work.getArrayOfWritePointers(), 2, n);
        for (auto& slot : graph.master.slots) graph.processSlot(*slot, master, n);
        for (int channel = 0; channel < 2; ++channel) output.copyFrom(channel, 0, master, channel, 0, n);
    };
    for (const bool maximumLatency : {false, true})
    {
        ProcessGraph adopted, original;
        std::vector<int> callsNew, callsOld;
        callsNew.reserve(512); callsOld.reserve(512);
        const auto populate = [&](ProcessGraph& graph, std::vector<int>& calls)
        {
            graph.protection = false; graph.addLane(); graph.addLane();
            int identity = 1;
            for (int lane = 0; lane < 3; ++lane)
            {
                for (int slot = 0; slot < (lane == 1 ? 1 : 2); ++slot)
                {
                    auto item = std::make_unique<Slot>();
                    const int delay = maximumLatency ? (lane == 2 && slot == 0 ? ProcessGraph::maxLatency : 0)
                                                     : (lane + 1) * (slot + 1) * 7;
                    item->processor = std::make_unique<PatchProbe>(identity++, delay, calls);
                    graph.lanes[size_t(lane)]->slots.push_back(std::move(item));
                }
                graph.lanes[size_t(lane)]->gainDb = float(-lane * 3);
                graph.lanes[size_t(lane)]->pan = float(lane - 1) * .23f;
            }
            graph.lanes[2]->outputConnected = false; // Longest branch remains in PDC.
            auto insert = std::make_unique<Slot>();
            insert->processor = std::make_unique<PatchProbe>(identity, maximumLatency ? ProcessGraph::maxLatency : 19, calls);
            graph.master.slots.push_back(std::move(insert));
        };
        populate(adopted, callsNew); populate(original, callsOld);
        const bool ready = adopted.prepare(48000, 256).isEmpty() && original.prepare(48000, 256).isEmpty();
        check(maximumLatency ? "legacy 524288 sample whole-path bound still prepares" : "legacy topology adopted after preparation", ready);
        if (!ready) continue;
        const auto h = adopted.preparedInputHistory(), old = original.preparedInputHistory();
        check("legacy PDC and opaque history preserved " + juce::String(int(maximumLatency)),
              adopted.pdcLatency == original.pdcLatency && h.kind == old.kind && h.samples == old.samples
              && h.warmupCoverageSamples == old.warmupCoverageSamples);
        juce::AudioBuffer<float> input(2, ProcessGraph::maxFrames), actual(2, ProcessGraph::maxFrames), expected(2, ProcessGraph::maxFrames);
        bool pcm = true, meters = true;
        int absolute = 0;
        for (int iteration = 0; iteration < 20; ++iteration)
        {
            const int sizes[]{1, 7, 113, 256, 8192};
            const int n = sizes[iteration % 5];
            if (iteration == 3 || iteration == 7 || iteration == 12 || iteration == 16)
                for (auto* graph : {&adopted, &original})
                {
                    graph->lanes[0]->gainDb = iteration == 3 ? -12.f : -1.f;
                    graph->lanes[1]->pan = iteration == 7 ? -.5f : .4f;
                    graph->lanes[1]->solo = iteration == 12;
                    graph->lanes[2]->outputConnected = iteration == 16;
                    graph->lanes[0]->slots[0]->bypass = iteration == 7;
                    graph->noteControlChange();
                }
            for (int channel = 0; channel < 2; ++channel)
                for (int i = 0; i < n; ++i)
                    input.setSample(channel, i, float(.16 * std::sin((absolute + i) * .013 + channel * .7)));
            legacy(original, input, expected, n);
            adopted.process(input.getArrayOfReadPointers(), 2, actual.getArrayOfWritePointers(), 2, n);
            for (int channel = 0; channel < 2; ++channel)
                pcm &= std::memcmp(actual.getReadPointer(channel), expected.getReadPointer(channel), size_t(n) * sizeof(float)) == 0;
            for (size_t lane = 0; lane < adopted.lanes.size(); ++lane)
                meters &= adopted.lanes[lane]->peak.load() == original.lanes[lane]->peak.load();
            absolute += n;
        }
        check("legacy variable-block automated wet PCM bit-exact " + juce::String(int(maximumLatency)), pcm);
        check("legacy branch meter values preserved " + juce::String(int(maximumLatency)), meters);
        check("legacy lane-major plugin invocation preserved " + juce::String(int(maximumLatency)), callsNew == callsOld);
    }
    {
        ProcessGraph graph;
        graph.addLane(); graph.addLane(); graph.protection = false;
        graph.lanes[0]->gainDb = -6; graph.lanes[1]->gainDb = -3; graph.master.gainDb = -9;
        const auto a = graph.lanes[0]->instanceId, bus = graph.lanes[1]->instanceId;
        std::vector<ProcessGraph::RouteConnection> edges;
        const auto pair = [&](const juce::String& from, const juce::String& to, int port = 0)
        { for (int ch=0;ch<2;++ch) edges.push_back({from,ch,to,ch,port}); };
        pair("INPUT",a); pair(a,bus); pair("INPUT",bus,1);
        pair(bus,"MIX"); pair("INPUT","MIX",1); pair("MIX","OUTPUT");
        check("temporary channel audition rejects an unprepared owner", !graph.canAuditionChannel(0) && !graph.setChannelAudition(0));
        const bool ready = graph.setRoutingConnections(edges).isEmpty() && graph.prepare(48000,64).isEmpty();
        check("temporary channel audition prepares actual serial mixer endpoints", ready && graph.canAuditionChannel(0) && graph.canAuditionChannel(1)
            && !graph.canAuditionChannel(2) && !graph.setChannelAudition(2) && !graph.setChannelAudition(-2));
        if (ready)
        {
            const int latency = graph.pdcLatency;
            const auto saved = juce::JSON::toString(graph.session());
            juce::AudioBuffer<float> input(2,64),output(2,64);
            for (int n=0;n<64;++n) { input.setSample(0,n,.2f); input.setSample(1,n,-.1f); }
            const auto render = [&]
            { for (int block=0;block<20;++block) graph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,64); };
            const auto transfer = [&](float gain)
            { return std::abs(output.getSample(0,63)-.2f*gain) < 2e-6f
                && std::abs(output.getSample(1,63)+.1f*gain) < 2e-6f; };
            const float gainA = std::pow(10.f,-6.f/20), gainBus = std::pow(10.f,-3.f/20), master = std::pow(10.f,-9.f/20);
            render();
            check("production audition baseline includes serial bus inputs and direct shared-source bypass", transfer(((gainA+1)*gainBus+1)*master));
            graph.referenceInput = true;
            const bool selected = graph.setChannelAudition(0);
            render();
            check("production channel audition retains upstream channel and downstream bus with MASTER gain", selected
                && graph.channelAuditionLane() == 0 && !graph.referenceInput.load() && transfer(gainA*gainBus*master));
            check("temporary audition selection does not change the saved graph document", saved == juce::JSON::toString(graph.session()));
            const bool selectedBus = graph.setChannelAudition(1); render();
            check("production bus audition retains its two upstream inputs and excludes direct output bypass", selectedBus
                && graph.channelAuditionLane() == 1 && transfer((gainA+1)*gainBus*master));
            const bool returned = graph.setChannelAudition(-1); render();
            check("return mix preserves gain pan mute solo wiring and declared PDC", returned && graph.channelAuditionLane() == -1
                && transfer(((gainA+1)*gainBus+1)*master) && graph.pdcLatency == latency
                && saved == juce::JSON::toString(graph.session()));
            graph.lanes[1]->solo = true;
            check("output-connected legacy solo must be cleared before temporary audition", !graph.canAuditionChannel(0)
                && !graph.setChannelAudition(0) && graph.lanes[1]->solo.load() && graph.channelAuditionLane() == -1);
            graph.lanes[1]->solo = false;
            graph.lanes[0]->mute = true; graph.noteControlChange();
            const bool mutedSelected = graph.setChannelAudition(0); render();
            check("temporary audition honors a muted selected channel without rewriting mute", mutedSelected
                && transfer(0) && graph.lanes[0]->mute.load());
            graph.release();
            check("release clears temporary audition and eligibility", graph.channelAuditionLane() == -1 && !graph.canAuditionChannel(0));
            const bool preparedAgain = graph.prepare(48000,64).isEmpty();
            check("prepare never restores a previous temporary audition selection", preparedAgain && graph.channelAuditionLane() == -1);
        }
    }
    {
        ProcessGraph graph; graph.addLane(); graph.protection = false;
        graph.lanes[0]->gainDb = -6; graph.lanes[1]->gainDb = -12;
        bool ok = graph.prepare(48000,64).isEmpty(); graph.running = true;
        juce::AudioBuffer<float> input(2,64),output(2,64);
        for (int n=0;n<64;++n) { input.setSample(0,n,.1f); input.setSample(1,n,-.1f); }
        const auto blocks = [&](int count)
        { for (int n=0;n<count;++n) graph.process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,64); };
        ok &= graph.requestRmsMatch(); blocks(1300);
        ProcessGraph::RmsMatch result;
        ok &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::none && graph.applyRmsMatch();
        const float applied = graph.rmsMatchReferenceTrimDb();
        const bool selected = graph.setChannelAudition(0);
        check("channel audition invalidates an applied full-mix match and blocks new match requests", ok && applied < -1
            && selected && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0
            && !graph.applyRmsMatch() && !graph.requestRmsMatch() && !graph.requestLoudnessMatch());
        blocks(20);
        const float expected = .1f * std::pow(10.f,-6.f/20);
        check("implicit parallel graph audition isolates one lane after the fade", selected
            && std::abs(output.getSample(0,63)-expected) < 2e-6f && std::abs(output.getSample(1,63)+expected) < 2e-6f);
        const bool returned = graph.setChannelAudition(-1);
        check("returning from audition cannot reapply a stale match but permits a fresh capture", returned
            && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0 && !graph.applyRmsMatch()
            && graph.requestRmsMatch());
        graph.running = false; graph.release();
    }
    auto* report = new juce::DynamicObject();
    report->setProperty("cases", juce::var(cases)); report->setProperty("count", cases.size()); report->setProperty("failed", failed);
    report->setProperty("claimLimit", "Offline deterministic legacy wet-path adoption and bounded temporary channel-audition transfer; not arbitrary routing UI, physical stream, every third-party plugin, realtime cost or audio quality qualification.");
    return juce::var(report);
}
}
