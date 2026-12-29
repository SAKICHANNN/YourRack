#pragma once
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>
#include <memory>
#include <vector>

namespace aura
{
// Device-independent stereo routing. One processing owner; prepare/release and
// destruction require that owner to be quiescent. Topology stays immutable
// between successful preparation and release; only buffers/delay state advance.
class PatchGraph
{
public:
    enum class Kind { source, processor, mixer, sink };
    struct Node
    {
        int id;
        Kind kind;
        // The callback itself implements this delay. Routing adds only the
        // compensation needed to align arriving channels/ports.
        int latencySamples = 0;
        // Processors may expose a second stereo detector input. All other
        // kinds keep this default; mixer capacity is defined by its kind.
        int inputPorts = 1;
    };
    struct Connection
    {
        int source, sourceChannel, destination, destinationChannel;
        // Mixers accept ports 0..7. Processors accept their declared ports;
        // processor port 1 is an auxiliary stereo input, never an output.
        // Each port/channel socket accepts one connection. Fanout is allowed.
        int inputPort = 0;
        bool operator==(const Connection&) const = default;
    };
    using ProcessorCallback = void (*)(void* context, int nodeId,
        juce::AudioBuffer<float>& buffer, int frames) noexcept;
    static constexpr int maxFrames = 8192, maxNodes = 128, maxConnections = 2048, maxMixerInputs = 8;
    // Whole-path bound: existing ProcessGraph allows a 262144-sample branch
    // plus a 262144-sample MASTER chain. This is not its per-lane bound.
    static constexpr int maxLatency = 524288;
    // Aggregate mono compensation storage, separate from callback-owned delay.
    static constexpr size_t maxDelaySamples = size_t(maxLatency) * 16;

    PatchGraph();
    ~PatchGraph();
    PatchGraph(const PatchGraph&) = delete;
    PatchGraph& operator=(const PatchGraph&) = delete;

    // Builds privately and adopts only on complete success. A rejected graph
    // leaves the old prepared topology AND its running delay state untouched.
    // Exactly one source and sink; source/mixer/sink intrinsic latency is zero.
    // The sink floor preserves legacy alignment even when paths are unplugged.
    juce::String prepare(const std::vector<Node>&, const std::vector<Connection>&,
        int blockCapacity, int legacyAlignmentFloor = 0);
    void release() noexcept;
    bool prepared() const noexcept;
    int latencySamples() const noexcept;
    // Prepared sink ancestry, independent of SOURCE reachability. Intended for
    // preparation-time metadata; false for unknown IDs or an unprepared graph.
    bool contributesToOutput(int nodeId) const noexcept;

    // Quiescent owner only. Precompile single-node in-place audition paths at
    // the graph's actual processing rate. Indices refer to this exact list.
    // Keep all upstream inputs TO the selection and downstream paths FROM it
    // to the sink; other contributions fade over 20 ms. Latency/schedule stay
    // unchanged. Nonlinear downstream processors and their tails keep running.
    juce::String prepareAuditions(const std::vector<int>& nodeIds, double sampleRate);

    // Stereo arrays have two entries; null input/channel supplies silence and
    // null output/channel discards it. Input and output may alias. Callback is
    // required when sink-ancestor processors exist and receives
    // getNumSamples()==frames.
    // Every processor with a cable path to the sink runs once. Inputs with no
    // cable supply silence, so generators and tails still run without SOURCE.
    // Machines with no path to the sink do not advance their callback state.
    // Callback must neither allocate nor change buffer topology or throw.
    // Two-port processors receive four channels: main L/R at 0/1 and auxiliary
    // L/R at 2/3. Only main L/R can feed cables. Other processors receive two.
    // Invalid requests clear supplied output and do not advance prepared state.
    bool process(const float* const* input, float* const* output, int frames,
        void* context, ProcessorCallback, int auditionIndex = -1) noexcept;

private:
    struct Program;
    std::unique_ptr<Program> program;
};

// Offline PCM/validation checks only; no devices or platform transport.
juce::var runPatchGraphTests();
}
