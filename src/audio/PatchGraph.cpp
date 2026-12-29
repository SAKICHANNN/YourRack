#include "PatchGraph.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace aura
{
namespace
{
struct MonoDelay
{
    std::vector<float> ring;
    size_t position = 0;
    float next(float value) noexcept
    {
        if (ring.empty()) return value;
        const auto delayed = ring[position];
        ring[position] = value;
        if (++position == ring.size()) position = 0;
        return delayed;
    }
};
void clearOutput(float* const* output, int frames) noexcept
{
    if (output && frames > 0)
        for (int channel = 0; channel < 2; ++channel)
            if (output[channel]) juce::FloatVectorOperations::clear(output[channel], frames);
}
}

struct PatchGraph::Program
{
    struct RuntimeNode
    {
        Node declaration;
        int arrival = 0, outputLatency = 0;
        bool contributesToOutput = false;
        juce::AudioBuffer<float> output;
        std::vector<size_t> incoming;
    };
    struct RuntimeEdge
    {
        Connection declaration;
        size_t source = 0, destination = 0;
        int compensation = 0;
        MonoDelay delay;
        juce::SmoothedValue<float> auditionGate;
    };
    std::vector<RuntimeNode> nodes;
    std::vector<RuntimeEdge> edges;
    std::vector<size_t> order;
    std::vector<std::vector<uint8_t>> auditionMasks;
    int activeAudition = -1;
    // Shared by sequential mixer operations; sums round to float once per node.
    juce::AudioBuffer<double> sum;
    size_t source = 0, sink = 0;
    int capacity = 0, latency = 0, processors = 0;
};

PatchGraph::PatchGraph() = default;
PatchGraph::~PatchGraph() = default;
void PatchGraph::release() noexcept { program.reset(); }
bool PatchGraph::prepared() const noexcept { return bool(program); }
int PatchGraph::latencySamples() const noexcept { return program ? program->latency : 0; }
bool PatchGraph::contributesToOutput(int nodeId) const noexcept
{
    if (program)
        for (const auto& node : program->nodes)
            if (node.declaration.id == nodeId) return node.contributesToOutput;
    return false;
}

juce::String PatchGraph::prepare(const std::vector<Node>& nodes,
    const std::vector<Connection>& connections, int blockCapacity, int legacyAlignmentFloor)
{
    if (nodes.empty() || nodes.size() > size_t(maxNodes) || connections.size() > size_t(maxConnections)
        || blockCapacity < 1 || blockCapacity > maxFrames || legacyAlignmentFloor < 0
        || legacyAlignmentFloor > maxLatency) return "Patch graph exceeds node, cable, buffer or latency limits.";
    try
    {
        auto candidate = std::make_unique<Program>();
        candidate->capacity = blockCapacity;
        candidate->nodes.reserve(nodes.size());
        candidate->edges.reserve(connections.size());
        candidate->order.reserve(nodes.size());
        int sources = 0, sinks = 0;
        for (size_t index = 0; index < nodes.size(); ++index)
        {
            const auto& node = nodes[index];
            if (node.id < 0 || node.latencySamples < 0 || node.latencySamples > maxLatency
                || (node.kind != Kind::source && node.kind != Kind::processor
                    && node.kind != Kind::mixer && node.kind != Kind::sink)
                || (node.kind != Kind::processor && node.latencySamples != 0)
                || node.inputPorts < 1 || node.inputPorts > 2
                || (node.kind != Kind::processor && node.inputPorts != 1))
                return "Invalid patch machine ID, kind, intrinsic latency or input ports.";
            for (size_t previous = 0; previous < index; ++previous)
                if (nodes[previous].id == node.id) return "Duplicate patch machine ID.";
            if (node.kind == Kind::source) { candidate->source = index; ++sources; }
            if (node.kind == Kind::sink) { candidate->sink = index; ++sinks; }
            Program::RuntimeNode runtime;
            runtime.declaration = node;
            candidate->nodes.push_back(std::move(runtime));
        }
        if (sources != 1 || sinks != 1) return "Patch graph requires exactly one source and one sink.";
        std::vector<int> indegree(nodes.size(), 0);
        const auto find = [&](int id) -> size_t
        {
            for (size_t index = 0; index < nodes.size(); ++index) if (nodes[index].id == id) return index;
            return nodes.size();
        };
        for (size_t index = 0; index < connections.size(); ++index)
        {
            const auto& edge = connections[index];
            const auto source = find(edge.source), destination = find(edge.destination);
            if (source == nodes.size() || destination == nodes.size() || source == destination
                || edge.sourceChannel < 0 || edge.sourceChannel > 1
                || edge.destinationChannel < 0 || edge.destinationChannel > 1
                || edge.inputPort < 0 || edge.inputPort >= maxMixerInputs
                || nodes[source].kind == Kind::sink || nodes[destination].kind == Kind::source
                || (nodes[destination].kind != Kind::mixer
                    && edge.inputPort >= nodes[destination].inputPorts))
                return "Invalid patch cable endpoint, direction, channel or input port.";
            for (size_t previous = 0; previous < index; ++previous)
            {
                const auto& earlier = connections[previous];
                if (earlier == edge) return "Duplicate patch cable.";
                if (earlier.destination == edge.destination && earlier.destinationChannel == edge.destinationChannel
                    && earlier.inputPort == edge.inputPort) return "Patch input socket is already occupied.";
            }
            Program::RuntimeEdge runtime;
            runtime.declaration = edge; runtime.source = source; runtime.destination = destination;
            candidate->edges.push_back(std::move(runtime));
            // Retain exact document connection order, especially for summation.
            candidate->nodes[destination].incoming.push_back(index);
            ++indegree[destination];
        }
        // Stable list-priority Kahn order includes disconnected components.
        // Re-select the first eligible declaration after every node, preserving
        // legacy lane-major plugin calls rather than interleaving their chains.
        std::vector<bool> visited(nodes.size(), false);
        while (candidate->order.size() < nodes.size())
        {
            size_t index = nodes.size();
            for (size_t search = 0; search < nodes.size(); ++search)
                if (!visited[search] && indegree[search] == 0) { index = search; break; }
            if (index == nodes.size()) return "Patch graph contains a feedback cycle.";
            visited[index] = true;
            candidate->order.push_back(index);
            for (const auto& edge : candidate->edges)
                if (edge.source == index) --indegree[edge.destination];
        }
        size_t delaySamples = 0;
        for (const auto index : candidate->order)
        {
            auto& node = candidate->nodes[index];
            for (const auto edgeIndex : node.incoming)
                node.arrival = std::max(node.arrival, candidate->nodes[candidate->edges[edgeIndex].source].outputLatency);
            if (index == candidate->sink) node.arrival = std::max(node.arrival, legacyAlignmentFloor);
            if (node.arrival > maxLatency - node.declaration.latencySamples)
                return "Patch path latency exceeds the safe whole-graph limit.";
            node.outputLatency = node.arrival + node.declaration.latencySamples;
            for (const auto edgeIndex : node.incoming)
            {
                auto& edge = candidate->edges[edgeIndex];
                edge.compensation = node.arrival - candidate->nodes[edge.source].outputLatency;
                if (size_t(edge.compensation) > maxDelaySamples - delaySamples)
                    return "Patch compensation exceeds the aggregate delay storage limit.";
                delaySamples += size_t(edge.compensation);
            }
        }
        candidate->latency = candidate->nodes[candidate->sink].outputLatency;
        // Validate and derive latency for the whole document above, then
        // compile only sink ancestors into the immutable callback schedule.
        // Reverse topological propagation includes generators and tail chains
        // whose inputs have no SOURCE path, and preserves eligible-node order.
        candidate->nodes[candidate->sink].contributesToOutput = true;
        for (auto next = candidate->order.rbegin(); next != candidate->order.rend(); ++next)
        {
            auto& node = candidate->nodes[*next];
            if (!node.contributesToOutput) continue;
            if (node.declaration.kind == Kind::processor) ++candidate->processors;
            for (const auto edgeIndex : node.incoming)
                candidate->nodes[candidate->edges[edgeIndex].source].contributesToOutput = true;
        }
        candidate->order.erase(std::remove_if(candidate->order.begin(), candidate->order.end(),
            [&](size_t index) { return !candidate->nodes[index].contributesToOutput; }), candidate->order.end());
        // Complete every potentially throwing allocation before adoption.
        for (auto& node : candidate->nodes)
        {
            node.output.setSize(node.declaration.kind == Kind::processor
                ? 2 * node.declaration.inputPorts : 2, blockCapacity);
            node.output.clear();
        }
        for (auto& edge : candidate->edges)
        {
            edge.delay.ring.assign(size_t(edge.compensation), 0.0f);
            edge.auditionGate.setCurrentAndTargetValue(1.0f);
        }
        candidate->sum.setSize(2, blockCapacity); candidate->sum.clear();
        program = std::move(candidate);
        return {};
    }
    catch (...) { return "Cannot allocate or compile patch graph. Previous program retained."; }
}

juce::String PatchGraph::prepareAuditions(const std::vector<int>& nodeIds, double sampleRate)
{
    if (!program || !std::isfinite(sampleRate) || sampleRate < 8000 || sampleRate > 384000
        || nodeIds.size() > size_t(maxMixerInputs)) return "Invalid channel audition preparation.";
    try
    {
        auto& p = *program;
        std::vector<std::vector<uint8_t>> masks;
        masks.reserve(nodeIds.size());
        for (size_t plan = 0; plan < nodeIds.size(); ++plan)
        {
            size_t selected = p.nodes.size();
            for (size_t index = 0; index < p.nodes.size(); ++index)
                if (p.nodes[index].declaration.id == nodeIds[plan]) selected = index;
            if (selected == p.nodes.size() || !p.nodes[selected].contributesToOutput
                || p.nodes[selected].declaration.kind == Kind::source
                || p.nodes[selected].declaration.kind == Kind::sink
                || std::find(nodeIds.begin(), nodeIds.begin() + plan, nodeIds[plan]) != nodeIds.begin() + plan)
                return "Channel audition requires distinct output-connected processing nodes.";

            std::vector<uint8_t> upstream(p.nodes.size(), 0), downstream(p.nodes.size(), 0);
            upstream[selected] = downstream[selected] = 1;
            for (auto next = p.order.rbegin(); next != p.order.rend(); ++next)
                if (upstream[*next])
                    for (const auto edge : p.nodes[*next].incoming) upstream[p.edges[edge].source] = 1;
            for (const auto index : p.order)
                for (const auto edge : p.nodes[index].incoming)
                    if (downstream[p.edges[edge].source]) downstream[index] = 1;

            std::vector<uint8_t> mask(p.edges.size(), 0);
            for (size_t edge = 0; edge < p.edges.size(); ++edge)
            {
                const auto& e = p.edges[edge];
                // Node ancestry is conservative for stereo processors, which
                // may mix L/R internally. Do not infer per-channel independence.
                mask[edge] = uint8_t(p.nodes[e.destination].contributesToOutput
                    && (upstream[e.destination] || downstream[e.source]));
            }
            masks.push_back(std::move(mask));
        }
        p.auditionMasks = std::move(masks);
        p.activeAudition = -1;
        for (auto& edge : p.edges)
        {
            edge.auditionGate.reset(sampleRate, .02);
            edge.auditionGate.setCurrentAndTargetValue(1.0f);
        }
        return {};
    }
    catch (...) { return "Cannot allocate channel audition paths. Previous paths retained."; }
}

bool PatchGraph::process(const float* const* input, float* const* output, int frames,
    void* context, ProcessorCallback callback, int auditionIndex) noexcept
{
    if (!program || frames < 1 || frames > program->capacity || (program->processors && !callback)
        || auditionIndex < -1 || (auditionIndex >= 0 && size_t(auditionIndex) >= program->auditionMasks.size()))
    { clearOutput(output, frames); return false; }
    juce::ScopedNoDenormals noDenormals;
    auto& p = *program;
    if (p.activeAudition != auditionIndex)
    {
        for (size_t edge = 0; edge < p.edges.size(); ++edge)
            p.edges[edge].auditionGate.setTargetValue(auditionIndex < 0 ? 1.0f
                : float(p.auditionMasks[size_t(auditionIndex)][edge]));
        p.activeAudition = auditionIndex;
    }
    // Cache the source before writing any output, including in-place calls.
    auto& source = p.nodes[p.source].output;
    for (int channel = 0; channel < 2; ++channel)
    {
        if (input && input[channel]) source.copyFrom(channel, 0, input[channel], frames);
        else source.clear(channel, 0, frames);
    }
    for (const auto index : p.order)
    {
        auto& node = p.nodes[index];
        if (node.declaration.kind == Kind::source) continue;
        node.output.clear(0, frames);
        const bool mixer = node.declaration.kind == Kind::mixer;
        if (mixer) p.sum.clear(0, frames);
        for (const auto edgeIndex : node.incoming)
        {
            auto& edge = p.edges[edgeIndex];
            const auto* samples = p.nodes[edge.source].output.getReadPointer(edge.declaration.sourceChannel);
            const auto nextSample = [&](float sample) noexcept
            {
                // Always advance compensation, including fully closed paths.
                const auto delayed = edge.delay.next(sample);
                const auto gain = edge.auditionGate.getNextValue();
                return gain == 1.0f ? delayed : gain == 0.0f ? 0.0f : delayed * gain;
            };
            if (mixer)
            {
                auto* sum = p.sum.getWritePointer(edge.declaration.destinationChannel);
                for (int sample = 0; sample < frames; ++sample) sum[sample] += double(nextSample(samples[sample]));
            }
            else
            {
                auto* destination = node.output.getWritePointer(2 * edge.declaration.inputPort
                    + edge.declaration.destinationChannel);
                for (int sample = 0; sample < frames; ++sample) destination[sample] = nextSample(samples[sample]);
            }
        }
        if (mixer)
            for (int channel = 0; channel < 2; ++channel)
            {
                const auto* sum = p.sum.getReadPointer(channel);
                auto* samples = node.output.getWritePointer(channel);
                for (int sample = 0; sample < frames; ++sample) samples[sample] = float(sum[sample]);
            }
        if (node.declaration.kind == Kind::processor)
        {
            // JUCE uses inline pointer storage for this two/four-channel external
            // view; the view neither allocates sample memory nor owns it.
            juce::AudioBuffer<float> view(node.output.getArrayOfWritePointers(),
                node.output.getNumChannels(), frames);
            callback(context, node.declaration.id, view, frames);
        }
    }
    const auto& sink = p.nodes[p.sink].output;
    if (output)
        for (int channel = 0; channel < 2; ++channel)
            if (output[channel]) juce::FloatVectorOperations::copy(output[channel], sink.getReadPointer(channel), frames);
    return true;
}

namespace
{
struct PatchTestEffects
{
    struct Effect
    {
        int operation = 0, calls = 0, expectedChannels = 2;
        float gain = 1;
        std::array<std::vector<float>, 2> delay;
        size_t position = 0;
    };
    std::array<Effect, PatchGraph::maxNodes> effects;
    std::array<int, PatchGraph::maxNodes> callOrder{};
    size_t callCount = 0;
    bool viewsCorrect = true;
    static void process(void* opaque, int id, juce::AudioBuffer<float>& buffer, int frames) noexcept
    {
        auto& context = *static_cast<PatchTestEffects*>(opaque);
        if (context.callCount < context.callOrder.size()) context.callOrder[context.callCount++] = id;
        auto& effect = context.effects[size_t(id)]; ++effect.calls;
        context.viewsCorrect &= buffer.getNumChannels() == effect.expectedChannels && buffer.getNumSamples() == frames;
        for (int sample = 0; sample < frames; ++sample)
        {
            for (int channel = 0; channel < 2; ++channel)
            {
                auto value = buffer.getSample(channel, sample);
                if (effect.operation == 1) value *= value;
                else if (effect.operation == 2) value *= effect.gain;
                else if (effect.operation == 3)
                {
                    const auto delayed = effect.delay[size_t(channel)][effect.position];
                    effect.delay[size_t(channel)][effect.position] = value; value = delayed;
                }
                else if (effect.operation == 4) value = effect.gain;
                else if (effect.operation == 5 && buffer.getNumChannels() == 4)
                    value *= buffer.getSample(2 + channel, sample) != 0 ? effect.gain : 1.0f;
                buffer.setSample(channel, sample, value);
            }
            // A plug-in may write its auxiliary channels. The next block must
            // still provide silence at every unplugged auxiliary socket.
            if (effect.operation == 5 && buffer.getNumChannels() == 4)
            {
                buffer.setSample(2, sample, 1.0f);
                buffer.setSample(3, sample, 1.0f);
            }
            if (effect.operation == 3 && ++effect.position == effect.delay[0].size()) effect.position = 0;
        }
    }
    void delay(int id, int samples)
    {
        auto& effect = effects[size_t(id)]; effect.operation = 3;
        for (auto& channel : effect.delay) channel.assign(size_t(samples), 0.0f);
    }
};
using PN = PatchGraph::Node;
using PE = PatchGraph::Connection;
using PK = PatchGraph::Kind;
void stereoEdges(std::vector<PE>& edges, int from, int to, int port = 0)
{ edges.push_back({from, 0, to, 0, port}); edges.push_back({from, 1, to, 1, port}); }
}

juce::var runPatchGraphTests()
{
    juce::Array<juce::var> cases;
    int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* entry = new juce::DynamicObject(); entry->setProperty("name", name); entry->setProperty("passed", passed);
        cases.add(juce::var(entry)); if (!passed) ++failed;
    };
    const auto near = [](float actual, float expected) { return std::abs(actual - expected) < 1.0e-6f; };
    {
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor},{2,PK::processor,0,2},{3,PK::sink}};
        std::vector<PE> edges; stereoEdges(edges,0,2); stereoEdges(edges,1,2,1); stereoEdges(edges,2,3);
        effects.effects[1].operation = 4; effects.effects[1].gain = .25f;
        effects.effects[2].operation = 5; effects.effects[2].gain = .5f; effects.effects[2].expectedChannels = 4;
        juce::AudioBuffer<float> input(2,17), output(2,17);
        for (int n=0;n<17;++n) { input.setSample(0,n,.5f); input.setSample(1,n,-.25f); }
        bool valid = graph.prepare(nodes,edges,32).isEmpty() && graph.contributesToOutput(1)
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),17,&effects,PatchTestEffects::process);
        for (int n=0;n<17;++n) valid &= output.getSample(0,n)==.25f && output.getSample(1,n)==-.125f;
        check("stereo auxiliary-only generator controls main PCM through a four-channel consumer",valid
            && effects.viewsCorrect && effects.effects[1].calls==1 && effects.effects[2].calls==1);

        effects.effects[1].gain = 0;
        valid = graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),5,&effects,PatchTestEffects::process);
        for (int n=0;n<5;++n) valid &= output.getSample(0,n)==.5f && output.getSample(1,n)==-.25f;
        check("silent connected auxiliary input releases detector-controlled main gain",valid && effects.viewsCorrect);

        edges.clear(); stereoEdges(edges,0,2); stereoEdges(edges,2,3);
        valid = graph.prepare(nodes,edges,32).isEmpty() && !graph.contributesToOutput(1);
        for (const int frames : {17,3,11})
        {
            valid &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),frames,&effects,PatchTestEffects::process);
            for (int n=0;n<frames;++n) valid &= output.getSample(0,n)==.5f && output.getSample(1,n)==-.25f;
        }
        check("unplugged stereo auxiliary input stays silent after processor writes across variable blocks",valid && effects.viewsCorrect);

        effects.effects[1].gain = .25f;
        edges.clear(); stereoEdges(edges,1,2,1); stereoEdges(edges,2,3);
        valid = graph.prepare(nodes,edges,32).isEmpty()
            && graph.process(nullptr,output.getArrayOfWritePointers(),17,&effects,PatchTestEffects::process);
        for (int n=0;n<17;++n) valid &= output.getSample(0,n)==0 && output.getSample(1,n)==0;
        check("auxiliary signal never sums directly into main output with main input unplugged",valid);
    }
    for (const bool slowAuxiliary : {false,true})
    {
        PatchGraph graph; PatchTestEffects effects;
        const int mainLatency = slowAuxiliary ? 3 : 11, auxiliaryLatency = slowAuxiliary ? 11 : 3;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor,mainLatency},
            {2,PK::processor,auxiliaryLatency},{3,PK::processor,0,2},{4,PK::sink}};
        std::vector<PE> edges; stereoEdges(edges,0,1); stereoEdges(edges,0,2);
        stereoEdges(edges,1,3); stereoEdges(edges,2,3,1); stereoEdges(edges,3,4);
        effects.delay(1,mainLatency); effects.delay(2,auxiliaryLatency);
        effects.effects[3].operation = 5; effects.effects[3].gain = .5f; effects.effects[3].expectedChannels = 4;
        juce::AudioBuffer<float> input(2,5),output(2,5);
        bool valid = graph.prepare(nodes,edges,5).isEmpty() && graph.latencySamples()==11;
        int position = 0;
        for (int block=0;block<5;++block)
        {
            input.clear(); if (block==0) { input.setSample(0,0,.5f); input.setSample(1,0,-.25f); }
            valid &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),5,&effects,PatchTestEffects::process);
            for (int n=0;n<5;++n,++position) valid &= output.getSample(0,n)==(position==11?.25f:0)
                && output.getSample(1,n)==(position==11?-.125f:0);
        }
        check(slowAuxiliary ? "slow auxiliary path delays main input for aligned detector action across blocks"
            : "slow main path delays auxiliary input for aligned detector action across blocks",valid && effects.viewsCorrect);
    }
    {
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor},{2,PK::processor,0,2},
            {3,PK::mixer},{4,PK::sink}};
        std::vector<PE> edges; stereoEdges(edges,0,2); stereoEdges(edges,1,2,1);
        stereoEdges(edges,2,3); stereoEdges(edges,0,3,1); stereoEdges(edges,3,4);
        effects.effects[1].operation = 4; effects.effects[1].gain = .25f;
        effects.effects[2].operation = 5; effects.effects[2].gain = .5f; effects.effects[2].expectedChannels = 4;
        bool valid = graph.prepare(nodes,edges,64).isEmpty() && graph.prepareAuditions({2},48000).isEmpty();
        juce::AudioBuffer<float> input(2,64),output(2,64);
        for (int n=0;n<64;++n) { input.setSample(0,n,.5f); input.setSample(1,n,-.25f); }
        for (int block=0;block<20;++block)
            valid &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),64,&effects,PatchTestEffects::process,0);
        check("consumer audition retains its auxiliary generator while fading unrelated main contributions",valid
            && effects.effects[1].calls==20 && effects.viewsCorrect
            && output.getSample(0,63)==.25f && output.getSample(1,63)==-.125f);
    }
    {
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{6,PK::sink},{3,PK::processor},{0,PK::source},{5,PK::processor},
            {4,PK::mixer},{2,PK::processor},{1,PK::processor},{7,PK::processor}};
        std::vector<PE> edges;
        stereoEdges(edges,0,1); stereoEdges(edges,1,2); stereoEdges(edges,1,3);
        stereoEdges(edges,2,4,0); stereoEdges(edges,3,4,1); stereoEdges(edges,4,5); stereoEdges(edges,5,6);
        effects.effects[1].operation = effects.effects[5].operation = effects.effects[7].operation = 1;
        effects.effects[2].operation = effects.effects[3].operation = 2;
        effects.effects[2].gain = 2; effects.effects[3].gain = -1;
        juce::AudioBuffer<float> input(2,17), output(2,17);
        for (int i=0;i<17;++i) { input.setSample(0,i,.5f); input.setSample(1,i,-.4f); }
        const auto error = graph.prepare(nodes,edges,64);
        const bool ran = error.isEmpty() && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),17,&effects,PatchTestEffects::process);
        bool exact = ran;
        for (int i=0;i<17;++i) exact &= near(output.getSample(0,i),.0625f) && near(output.getSample(1,i),.0256f);
        check("shared nonlinear processing follows edge order rather than physical node order",exact);
        check("fanout consumers cannot mutate cached shared output",exact && effects.effects[1].calls==1
            && effects.effects[2].calls==1 && effects.effects[3].calls==1 && effects.effects[5].calls==1);
        check("output-disconnected processor has no callback while audible views remain stereo",ran && effects.effects[7].calls==0 && effects.viewsCorrect);
    }
    {
        PatchGraph graph;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor,PatchGraph::maxLatency},
            {2,PK::processor},{3,PK::sink}};
        const std::vector<PE> edges{{0,0,1,0},{1,0,2,0},{0,1,3,0}};
        juce::AudioBuffer<float> input(2,7),output(2,7);
        for(int i=0;i<7;++i){input.setSample(0,i,.25f);input.setSample(1,i,-.75f);}
        bool valid=graph.prepare(nodes,edges,7).isEmpty() && graph.latencySamples()==0
            && graph.contributesToOutput(0) && graph.contributesToOutput(3)
            && !graph.contributesToOutput(1) && !graph.contributesToOutput(2)
            && !graph.contributesToOutput(99)
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),7,nullptr,nullptr);
        for(int i=0;i<7;++i) valid &= output.getSample(0,i)==-.75f && output.getSample(1,i)==0;
        check("inactive source-fed chain needs no callback and leaves mono output latency and PCM intact",valid);
        graph.release();
        check("released graph has no output ancestry",!graph.contributesToOutput(0) && !graph.contributesToOutput(3));
    }
    {
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor},{2,PK::processor},{3,PK::sink}};
        std::vector<PE> edges;stereoEdges(edges,1,2);stereoEdges(edges,2,3);
        effects.effects[1].operation=4;effects.effects[1].gain=.125f;
        effects.effects[2].operation=2;effects.effects[2].gain=2;
        juce::AudioBuffer<float> output(2,5);
        bool valid=graph.prepare(nodes,edges,5).isEmpty() && !graph.contributesToOutput(0)
            && graph.contributesToOutput(1) && graph.contributesToOutput(2)
            && !graph.process(nullptr,output.getArrayOfWritePointers(),5,nullptr,nullptr)
            && graph.process(nullptr,output.getArrayOfWritePointers(),5,&effects,PatchTestEffects::process);
        for(int i=0;i<5;++i) valid &= output.getSample(0,i)==.25f && output.getSample(1,i)==.25f;
        check("sink-connected generator and downstream effect run with no SOURCE path",valid
            && effects.effects[1].calls==1 && effects.effects[2].calls==1 && effects.viewsCorrect);
    }
    {
        PatchGraph graph; PatchTestEffects effects;effects.delay(1,3);
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor,3},{2,PK::sink}};
        std::vector<PE> edges;stereoEdges(edges,0,1);stereoEdges(edges,1,2);
        juce::AudioBuffer<float> input(2,2),output(2,4);input.clear();
        input.setSample(0,0,.25f);input.setSample(1,0,-.5f);
        bool valid=graph.prepare(nodes,edges,4).isEmpty()
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),2,&effects,PatchTestEffects::process);
        edges.clear();stereoEdges(edges,1,2);
        valid &= graph.prepare(nodes,edges,4).isEmpty() && graph.latencySamples()==3
            && graph.process(nullptr,output.getArrayOfWritePointers(),4,&effects,PatchTestEffects::process);
        for(int i=0;i<4;++i) valid &= output.getSample(0,i)==(i==1?.25f:0)
            && output.getSample(1,i)==(i==1?-.5f:0);
        check("connected stateful tail advances on silence after SOURCE cable removal",valid && effects.effects[1].calls==2);
    }
    {
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor},{2,PK::processor},
            {3,PK::processor},{4,PK::processor},{5,PK::mixer},{6,PK::sink}};
        std::vector<PE> edges;stereoEdges(edges,0,1);stereoEdges(edges,1,2);
        stereoEdges(edges,0,3);stereoEdges(edges,3,4);stereoEdges(edges,2,5,0);stereoEdges(edges,4,5,1);stereoEdges(edges,5,6);
        juce::AudioBuffer<float> input(2,1),output(2,1);input.clear();
        const bool valid=graph.prepare(nodes,edges,1).isEmpty()
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),1,&effects,PatchTestEffects::process)
            && effects.callCount==4 && effects.callOrder[0]==1 && effects.callOrder[1]==2
            && effects.callOrder[2]==3 && effects.callOrder[3]==4;
        check("eligible-node priority preserves legacy lane-major linked-plugin calls",valid);
    }
    {
        PatchGraph graph; PatchTestEffects effects; effects.delay(1,3); effects.delay(2,11);
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor,3},{2,PK::processor,11},{3,PK::mixer},{4,PK::sink}};
        std::vector<PE> edges; stereoEdges(edges,0,1); stereoEdges(edges,0,2); stereoEdges(edges,1,3,0);
        stereoEdges(edges,2,3,1); stereoEdges(edges,3,4);
        juce::AudioBuffer<float> input(2,5),output(2,5); input.clear();
        bool valid = graph.prepare(nodes,edges,5).isEmpty() && graph.latencySamples()==11;
        int position=0;
        for (int chunk=0;chunk<5;++chunk)
        {
            input.clear(); if(chunk==0){input.setSample(0,0,.25f);input.setSample(1,0,-.5f);}
            valid &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),5,&effects,PatchTestEffects::process);
            for(int i=0;i<5;++i,++position) valid &= output.getSample(0,i)==(position==11?.5f:0)
                && output.getSample(1,i)==(position==11?-1.0f:0);
        }
        check("unequal processor latency merges impulses at one sample across block boundaries",valid);
    }
    {
        PatchGraph graph; const std::vector<PN> nodes{{0,PK::source},{1,PK::sink}};
        juce::AudioBuffer<float> input(2,7),output(2,7);
        for(int i=0;i<7;++i){input.setSample(0,i,.25f);input.setSample(1,i,-.75f);}
        bool valid=graph.prepare(nodes,{{0,1,1,0}},7).isEmpty()
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),7,nullptr,nullptr);
        for(int i=0;i<7;++i) valid &= output.getSample(0,i)==-.75f && output.getSample(1,i)==0;
        check("independent channel cable swaps R into L while unplugged R remains silent",valid);
        valid=graph.prepare(nodes,{{0,1,1,0},{0,0,1,1}},7).isEmpty()
            && graph.process(input.getArrayOfReadPointers(),input.getArrayOfWritePointers(),7,nullptr,nullptr);
        for(int i=0;i<7;++i) valid &= input.getSample(0,i)==-.75f && input.getSample(1,i)==.25f;
        check("stereo channel swap safely supports aliased source and output",valid);
    }
    {
        PatchGraph graph; PatchTestEffects effects; effects.delay(1,2);effects.delay(2,7);
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor,2},{2,PK::processor,7},{3,PK::processor},{4,PK::sink}};
        const std::vector<PE> edges{{0,0,1,0},{0,1,2,1},{1,0,3,0},{2,1,3,1},{3,0,4,0},{3,1,4,1}};
        juce::AudioBuffer<float> input(2,13),output(2,13);input.clear();input.setSample(0,0,.75f);input.setSample(1,0,-.25f);
        bool valid=graph.prepare(nodes,edges,13).isEmpty() && graph.latencySamples()==7
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),13,&effects,PatchTestEffects::process);
        for(int i=0;i<13;++i) valid &= output.getSample(0,i)==(i==7?.75f:0) && output.getSample(1,i)==(i==7?-.25f:0);
        check("ordinary stereo processor aligns unequal L and R input paths",valid);
    }
    {
        // A delayed original continues from its previous ring position after
        // rejection; rebuilding it would incorrectly repeat initial silence.
        PatchGraph graph; const std::vector<PN> original{{0,PK::source},{1,PK::sink}};
        const std::vector<PE> originalEdges{{0,0,1,0},{0,1,1,1}};
        juce::AudioBuffer<float> input(2,2),output(2,3);
        bool retained=graph.prepare(original,originalEdges,2,3).isEmpty();
        input.clear();input.setSample(0,0,.25f);input.setSample(1,0,-.5f);
        retained &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),2,nullptr,nullptr);
        const std::vector<PN> cyclic{{0,PK::source},{1,PK::processor},{2,PK::processor},{3,PK::sink}};
        check("feedback cycle is rejected",graph.prepare(cyclic,{{1,0,2,0},{2,0,1,0}},2).isNotEmpty());
        check("feedback cycle closed only through auxiliary input is rejected",graph.prepare(
            {{0,PK::source},{1,PK::processor,0,2},{2,PK::processor},{3,PK::sink}},
            {{1,0,2,0},{2,0,1,0,1}},2).isNotEmpty());
        const std::vector<PN> occupied{{0,PK::source},{1,PK::processor},{2,PK::sink}};
        check("ordinary input refuses implicit fan-in",graph.prepare(occupied,{{0,0,1,0},{0,1,1,0}},2).isNotEmpty());
        check("output-disconnected path still rejects whole-graph latency overflow",graph.prepare(
            {{0,PK::source},{1,PK::processor,PatchGraph::maxLatency},{2,PK::processor,1},{3,PK::sink}},
            {{0,0,1,0},{1,0,2,0},{0,0,3,0}},2).contains("whole-graph"));
        std::vector<PE> oversizedCompensation;
        stereoEdges(oversizedCompensation,0,1);
        stereoEdges(oversizedCompensation,1,2,0);stereoEdges(oversizedCompensation,1,3,0);
        for(int port=1;port<8;++port) stereoEdges(oversizedCompensation,0,2,port);
        for(int port=1;port<3;++port) stereoEdges(oversizedCompensation,0,3,port);
        stereoEdges(oversizedCompensation,0,4);
        check("output-disconnected mixers still reject aggregate compensation storage overflow",graph.prepare(
            {{0,PK::source},{1,PK::processor,PatchGraph::maxLatency},{2,PK::mixer},{3,PK::mixer},{4,PK::sink}},
            oversizedCompensation,2).contains("aggregate delay storage"));
        input.clear();retained &= graph.latencySamples()==3
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),2,nullptr,nullptr);
        retained &= output.getSample(0,0)==0 && output.getSample(1,0)==0
            && output.getSample(0,1)==.25f && output.getSample(1,1)==-.5f;
        check("rejected topology preserves previous prepared delay history and sink alignment floor",retained);
        check("duplicate machine IDs rejected",graph.prepare({{0,PK::source},{0,PK::sink}}, {},2).isNotEmpty());
        check("duplicate cables rejected",graph.prepare(original,{{0,0,1,0},{0,0,1,0}},2).isNotEmpty());
        check("unknown endpoint rejected",graph.prepare(original,{{99,0,1,0}},2).isNotEmpty());
        check("channel outside L/R rejected",graph.prepare(original,{{0,2,1,0}},2).isNotEmpty());
        check("mixer port outside eight inputs rejected",graph.prepare({{0,PK::source},{1,PK::mixer},{2,PK::sink}},{{0,0,1,0,8}},2).isNotEmpty());
        check("source cannot receive cable",graph.prepare(original,{{1,0,0,0}},2).isNotEmpty());
        check("ordinary input cannot use extra mixer port",graph.prepare(original,{{0,0,1,0,1}},2).isNotEmpty());
        check("ordinary processor cannot receive undeclared auxiliary port",graph.prepare(
            {{0,PK::source},{1,PK::processor},{2,PK::sink}},{{0,0,1,0,1}},2).isNotEmpty());
        check("two-port processor rejects third input port",graph.prepare(
            {{0,PK::source},{1,PK::processor,0,2},{2,PK::sink}},{{0,0,1,0,2}},2).isNotEmpty());
        check("two-port processor auxiliary socket refuses implicit fan-in",graph.prepare(
            {{0,PK::source},{1,PK::processor,0,2},{2,PK::sink}},{{0,0,1,0,1},{0,1,1,0,1}},2).isNotEmpty());
        check("auxiliary buffer channels cannot be read by output cables",graph.prepare(
            {{0,PK::source},{1,PK::processor,0,2},{2,PK::sink}},{{1,2,2,0}},2).isNotEmpty());
        for (const int ports : {0,3,-1})
            check("processor rejects invalid input port declaration " + juce::String(ports),graph.prepare(
                {{0,PK::source},{1,PK::processor,0,ports},{2,PK::sink}}, {},2).isNotEmpty());
        for (const auto kind : {PK::source,PK::mixer,PK::sink})
            check("nonprocessor rejects auxiliary port declaration " + juce::String(int(kind)),graph.prepare(
                {{0,PK::source},{1,kind,0,2},{2,PK::sink}}, {},2).isNotEmpty());
        check("unknown machine kind with auxiliary ports is rejected",graph.prepare(
            {{0,PK::source},{1,static_cast<PK>(99),0,2},{2,PK::sink}}, {},2).isNotEmpty());
        check("whole-path overflow rejected",graph.prepare({{0,PK::source},{1,PK::processor,PatchGraph::maxLatency},{2,PK::processor,1},{3,PK::sink}},
            {{0,0,1,0},{1,0,2,0},{2,0,3,0}},2).isNotEmpty());
        output.clear();output.setSample(0,0,1);output.setSample(1,0,1);
        check("invalid block request produces silence",!graph.process(nullptr,output.getArrayOfWritePointers(),3,nullptr,nullptr)
            && output.getSample(0,0)==0 && output.getSample(1,0)==0);
    }
    {
        // The quiet term disappears with float intermediate sums. This also
        // checks document cable order independently of topological node order.
        PatchGraph graph; PatchTestEffects effects;
        std::vector<PN> nodes{{0,PK::source},{3,PK::processor},{1,PK::processor},{2,PK::processor},{4,PK::mixer},{5,PK::sink}};
        std::vector<PE> edges;
        for(int id=1;id<=3;++id) stereoEdges(edges,0,id);
        stereoEdges(edges,1,4,0);stereoEdges(edges,2,4,1);stereoEdges(edges,3,4,2);stereoEdges(edges,4,5);
        effects.effects[1].operation=effects.effects[2].operation=effects.effects[3].operation=2;
        effects.effects[1].gain=16777216.0f;effects.effects[2].gain=1;effects.effects[3].gain=-16777216.0f;
        juce::AudioBuffer<float> input(2,1),output(2,1);input.setSample(0,0,1);input.setSample(1,0,-1);
        const bool valid=graph.prepare(nodes,edges,1).isEmpty()
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),1,&effects,PatchTestEffects::process)
            && output.getSample(0,0)==1 && output.getSample(1,0)==-1;
        check("double mixer preserves quiet cancellation term with one float rounding",valid);
        // Double itself loses 2^-60 when it is first added to one. Physical
        // node 3 executes first, but summation must still obey cable order.
        const auto tiny=std::ldexp(1.0f,-60);
        effects.effects[1].gain=1;effects.effects[2].gain=-1;effects.effects[3].gain=tiny;
        const bool retained=graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),1,&effects,PatchTestEffects::process)
            && output.getSample(0,0)==tiny && output.getSample(1,0)==-tiny;
        check("document cable order preserves 2^-60 after positive and negative cancellation",retained);
        std::vector<PE> reordered;
        for(int id=1;id<=3;++id) stereoEdges(reordered,0,id);
        stereoEdges(reordered,1,4,0);stereoEdges(reordered,3,4,2);stereoEdges(reordered,2,4,1);stereoEdges(reordered,4,5);
        const bool rounded=graph.prepare(nodes,reordered,1).isEmpty()
            && graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),1,&effects,PatchTestEffects::process)
            && output.getSample(0,0)==0 && output.getSample(1,0)==0
            && !std::signbit(output.getSample(0,0)) && !std::signbit(output.getSample(1,0));
        check("explicitly reordered cable sum loses tiny term and retains positive zero",rounded);
    }
    {
        // Audible transfer oracle: shared gain -> two branches plus a direct
        // bypass -> nonlinear downstream bus. A node-wide mute would silence
        // the selected branch's dependencies or leave the bypass audible.
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{0,PK::source},{6,PK::processor},{1,PK::processor},
            {2,PK::processor},{3,PK::mixer},{4,PK::processor},{5,PK::sink}};
        std::vector<PE> edges;
        stereoEdges(edges,0,6); stereoEdges(edges,6,1); stereoEdges(edges,6,2);
        stereoEdges(edges,1,3); stereoEdges(edges,0,3,1); stereoEdges(edges,2,3,2);
        stereoEdges(edges,3,4); stereoEdges(edges,4,5);
        effects.effects[6].operation = effects.effects[1].operation = effects.effects[2].operation = 2;
        effects.effects[6].gain = .5f; effects.effects[1].gain = 2; effects.effects[2].gain = 3;
        effects.effects[4].operation = 1;
        const bool ready = graph.prepare(nodes,edges,64).isEmpty() && graph.prepareAuditions({1,3},48000).isEmpty();
        juce::AudioBuffer<float> input(2,64), output(2,64);
        for (int n=0;n<64;++n) { input.setSample(0,n,.2f); input.setSample(1,n,-.1f); }
        const auto render = [&](int selection)
        {
            bool ok = ready;
            for (int block=0;block<20;++block)
                ok &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),64,
                    &effects,PatchTestEffects::process,selection);
            return ok;
        };
        bool ok = render(-1);
        check("audition baseline retains coherent parallel and direct contributions before nonlinear bus",
            ok && near(output.getSample(0,63),.49f) && near(output.getSample(1,63),.1225f));
        ok &= render(0);
        check("single branch audition removes shared-upstream bypass and unrelated downstream inputs",
            ok && near(output.getSample(0,63),.04f) && near(output.getSample(1,63),.01f));
        check("audition retains all original output-connected processor callbacks",
            ok && effects.effects[6].calls == 40 && effects.effects[1].calls == 40
            && effects.effects[2].calls == 40 && effects.effects[4].calls == 40);
        ok &= render(1);
        check("bus audition preserves every upstream contributor instead of muting nonselected nodes",
            ok && near(output.getSample(0,63),.49f) && near(output.getSample(1,63),.1225f));
        ok &= render(0); ok &= render(-1);
        check("returning from branch audition restores original nonlinear mix",
            ok && near(output.getSample(0,63),.49f) && near(output.getSample(1,63),.1225f));
    }
    {
        PatchGraph graph; PatchTestEffects effects;
        const std::vector<PN> nodes{{0,PK::source},{1,PK::processor},{2,PK::mixer},{3,PK::sink}};
        std::vector<PE> edges{{0,1,1,0},{0,0,1,1}};
        stereoEdges(edges,1,2); stereoEdges(edges,0,2,1); stereoEdges(edges,2,3);
        bool ok = graph.prepare(nodes,edges,64).isEmpty() && graph.prepareAuditions({1},48000).isEmpty();
        juce::AudioBuffer<float> input(2,64), output(2,64);
        for (int n=0;n<64;++n) { input.setSample(0,n,.2f); input.setSample(1,n,-.1f); }
        for (int block=0;block<20;++block)
            ok &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),64,
                &effects,PatchTestEffects::process,0);
        check("audition keeps crossed stereo routing while excluding a separate same-source bus input",
            ok && near(output.getSample(0,63),-.1f) && near(output.getSample(1,63),.2f));
    }
    {
        const auto render = [&](int partition, double sampleRate, std::vector<float>& pcm, bool& ready)
        {
            PatchGraph graph; PatchTestEffects effects;
            const std::vector<PN> nodes{{0,PK::source},{1,PK::processor,7},{2,PK::processor},{3,PK::mixer},{4,PK::sink}};
            std::vector<PE> edges; stereoEdges(edges,0,1); stereoEdges(edges,0,2);
            stereoEdges(edges,1,3); stereoEdges(edges,2,3,1); stereoEdges(edges,3,4);
            effects.delay(1,7);
            ready &= graph.prepare(nodes,edges,64).isEmpty() && graph.prepareAuditions({1},sampleRate).isEmpty();
            const int ramp = int(sampleRate * .02), hold = ramp + 128;
            const int ends[]{128,128+hold,128+hold*2};
            const int selections[]{-1,0,-1};
            juce::AudioBuffer<float> input(2,64),output(2,64);
            for (int n=0;n<64;++n) { input.setSample(0,n,.1f); input.setSample(1,n,.1f); }
            int frame = 0;
            for (int segment=0;segment<3;++segment)
                while (frame < ends[segment])
                {
                    const int count = std::min(partition,ends[segment]-frame);
                    ready &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),count,
                        &effects,PatchTestEffects::process,selections[segment]);
                    pcm.insert(pcm.end(),output.getReadPointer(0),output.getReadPointer(0)+count);
                    frame += count;
                }
            ready &= graph.latencySamples() == 7;
            // Both paths must still present an impulse at the original frame 7
            // after return, including the delay on the previously gated path.
            input.clear(); output.clear();
            ready &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),64,
                &effects,PatchTestEffects::process,-1);
            input.setSample(0,0,.1f); input.setSample(1,0,.1f);
            ready &= graph.process(input.getArrayOfReadPointers(),output.getArrayOfWritePointers(),64,
                &effects,PatchTestEffects::process,-1);
            for (int n=0;n<64;++n) ready &= near(output.getSample(0,n),n == 7 ? .2f : 0.f);
        };
        for (const double sampleRate : {48000.,96000.})
        {
            bool ok = true; std::vector<float> coarse,split;
            render(64,sampleRate,coarse,ok); render(7,sampleRate,split,ok);
            const int ramp = int(sampleRate * .02), hold = ramp + 128;
            bool smooth = coarse.size() == size_t(128+hold*2);
            float maxStep = 0;
            for (size_t n=128;n<coarse.size();++n)
                maxStep = std::max(maxStep,std::abs(coarse[n]-coarse[n-1]));
            smooth &= maxStep < .0003f && near(coarse[size_t(128+hold-1)],.1f)
                && near(coarse.back(),.2f) && coarse[size_t(128+ramp/2)] > .11f;
            check("audition gates smoothly at processing rate and retain original compensated impulse " + juce::String(int(sampleRate)),ok && smooth);
            check("audition and return PCM are invariant to callback partition " + juce::String(int(sampleRate)),
                ok && coarse == split);
        }
    }
    auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);
    result->setProperty("cases",juce::var(cases));return juce::var(result);
}
}
