#pragma once
#include "Processors.h"
#include "AudioPeakEnvelope.h"
#include "PatchGraph.h"
#include "PeakLimiterKernel.h"
#include "KWeighting.h"
#include "Lv2HostParameters.h"
#include "session/SessionSchema.h"
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <chrono>
#include <limits>

namespace aura
{
class PluginLibrary;
struct PluginRecord;
class SlotParameterObservation;
// Stopped owner only. Keep observation lifetime coupled to the processor even
// when existing authoring code directly replaces a prepared slot's processor.
class SlotProcessor
{
  public:
    SlotProcessor() = default;
    ~SlotProcessor();
    SlotProcessor(const SlotProcessor&) = delete;
    SlotProcessor& operator=(const SlotProcessor&) = delete;
    template <typename Processor> SlotProcessor& operator=(std::unique_ptr<Processor> replacement)
    {
        reset();
        value = std::move(replacement);
        return *this;
    }
    SlotProcessor& operator=(std::nullptr_t) noexcept { reset(); return *this; }
    void reset(juce::AudioProcessor* replacement = nullptr) noexcept;
    juce::AudioProcessor* get() const noexcept { return value.get(); }
    juce::AudioProcessor* operator->() const noexcept { return value.get(); }
    juce::AudioProcessor& operator*() const noexcept { return *value; }
    explicit operator bool() const noexcept { return bool(value); }
    friend bool operator==(const SlotProcessor& processor, std::nullptr_t) noexcept { return !processor.value; }
    std::shared_ptr<SlotParameterObservation> observeParameters(std::atomic<uint64_t>& generation);
    bool latencyChangePending() const noexcept;
    void deferLifecycleRestarts() noexcept;
    bool lifecycleRestartPending(bool includeLatency = true) const noexcept;
  private:
    std::unique_ptr<juce::AudioProcessor> value;
    std::shared_ptr<SlotParameterObservation> observation;
    juce::AudioPluginExtensions::VST3Client* vst3 = nullptr;
};
struct PreparedInputHistory
{
    enum class Kind { unprepared, finite, unknown };
    Kind kind = Kind::unprepared;
    uint64_t samples = 0;
    // Known-node buffer coverage plus declared dry/PDC delays, even when the
    // full graph is unknown. This is not a settling horizon for recursive or
    // opaque processors; unknown samples remains zero, never a finite promise.
    uint64_t warmupCoverageSamples = 0;
    double sampleRate = 0;
};
struct Delay
{
    void prepare(int samples);
    void process(juce::AudioBuffer<float> &, int samples) noexcept;
    juce::AudioBuffer<float> ring;
    int length = 0, position = 0;
};
struct Slot
{
    // Audio-thread writer; stopped owner reads. Optional wall-time diagnostics,
    // not CPU accounting. Multiple calls may belong to one transport block.
    struct CallTiming
    {
        struct Call { juce::int64 begin = 0, end = 0; int frames = 0; };
        static constexpr size_t capacity = 32;
        std::array<Call, capacity> recent{};
        uint64_t calls = 0, invalid = 0, frames = 0;
        juce::int64 ticks = 0, maximum = 0;
        void record(juce::int64 begin, juce::int64 end, int count) noexcept
        {
            recent[calls % capacity] = { begin, end, count };
            ++calls;
            if (begin <= 0 || end < begin || count <= 0) { ++invalid; return; }
            frames += uint64_t(count);
            ticks += end - begin;
            maximum = juce::jmax(maximum, end - begin);
        }
    } callTiming;
    // Machine instance identity; distinct from the native plugin provider ID.
    juce::String instanceId{juce::Uuid().toString()};
    // Non-realtime document record follows this node through edits/reordering.
    juce::var sessionRecord;
    // Optional user label; native identity and processor names remain untouched.
    juce::String customName() const
    {
        const auto& value = sessionRecord["displayName"];
        if (!value.isString()) return {};
        const auto name = value.toString().replaceCharacters("\r\n\t", "   ").trim();
        return name.isNotEmpty() && name.length() <= 80 ? name : juce::String();
    }
    juce::String liveDisplayName() const
    { const auto name = customName(); return name.isNotEmpty() ? name : processor ? processor->getName() : description.name; }
    juce::var identity, locator;
    juce::PluginDescription description;
    juce::String builtin;
    juce::String sourceBundle;
    juce::MemoryBlock missingState;
    // LV2 host cache can contain edits not yet delivered to the opaque plugin
    // state. Stable-ID normalized values survive missing-plugin round trips.
    juce::var hostParameters;
    juce::String error;
    SlotProcessor processor;
    std::unique_ptr<Lv2HostParameters> lv2HostValues; // Destroy listeners before processor.
    std::atomic<bool> bypass{false};
    // Raw programme-output failure, latched by audio until the entire graph
    // successfully prepares again. Input sanitation is a separate contract.
    std::atomic<bool> nonFiniteOutput{false};
    // Host blend of latency-aligned programme dry/wet, independent of any
    // plugin Mix parameter. Bypass temporarily targets dry without changing it.
    std::atomic<float> hostMix{1};
    // Stopped-owner routing contract: stereo main plus one routed stereo key.
    // A declared mono native detector receives (L+R)/2 after both key legs' PDC.
    // Persisted even when the provider is missing; never changed by audio.
    bool externalSidechain = false;
    // Explicit stopped-owner exclusion of an unavailable external machine.
    // Immutable while prepared/running; persisted independently of bypass/MIX.
    bool offlineExcluded = false;
    // Physical machine output trim, after wet/bypass blending and before any
    // fanout. The peak is post-trim, before downstream machines/protection.
    std::atomic<float> nodeGainDb{0}, nodePeak{0};
    AudioPeakEnvelope nodeDisplayPeak;
    bool displayTouched = false; // Audio-thread callback-local publication only.
    Delay bypassDelay;
    juce::AudioBuffer<float> dry;
    int latency = 0;
    bool latencyInPreparedPath = false;
    juce::SmoothedValue<float> wetMix;
    juce::SmoothedValue<float> nodeGain;
};
struct Lane
{
    explicit Lane(juce::String label) : name(std::move(label)) {}
    juce::String name;
    juce::String instanceId{juce::Uuid().toString()};
    juce::var sessionRecord;
    std::vector<std::unique_ptr<Slot>> slots;
    std::atomic<float> gainDb{0}, pan{0}, peak{0};
    AudioPeakEnvelope displayPeak;
    bool displayTouched = false;
    std::atomic<bool> mute{false}, solo{false};
    // Stereo branch OUTPUT cable to the parallel sum. MASTER is fixed connected
    // and never consults this flag. Disconnecting retains processing/PDC state.
    std::atomic<bool> outputConnected{true};
    juce::AudioBuffer<float> work;
    Delay compensation;
    juce::SmoothedValue<float> leftGain, rightGain;
    int latency = 0;
};

// Device-independent graph. Owners must quiesce process before preparation,
// mutation, stop or destruction. Worker state capture uses an external real
// output-ticket fence; running alone is never that fence.
class ProcessGraph
{
  public:
    static constexpr int maxLanes = 8, maxSlots = 8, maxFrames = 8192, maxLatency = 262144;
    ProcessGraph();
    virtual ~ProcessGraph();
    juce::String prepare(double sampleRate, int block);
    // Stopped owner only, set before prepare. Default off: no clock queries.
    void setNodeTimingEnabled(bool enabled) noexcept { nodeTimingEnabled = enabled; }
    // Stopped processing owner only; allocates/serializes outside process().
    juce::var nodeTimingReport() const;
    // Stopped/released owner only. The device/transport stays at rate; the
    // complete compiled wet graph runs at rate * factor between FIR stages.
    // Unsupported requests never fall back to another factor.
    juce::String setOversamplingFactor(int factor);
    int getOversamplingFactor() const noexcept { return oversamplingFactor; }
    // Opt-in output stage, after downsampling, audition blending and MASTER.
    // Lookahead is sample-peak only: -1 dBFS / 100 ms, fixed ceil(3 ms) delay
    // even when protection is off. Mode changes require a released owner.
    enum class OutputGuardMode { hardClip, lookahead };
    juce::String setOutputGuardMode(OutputGuardMode);
    OutputGuardMode getOutputGuardMode() const noexcept { return outputGuardMode; }
    double internalSampleRate() const noexcept { return rate * oversamplingFactor; }
    int internalBlockSize() const noexcept { return juce::jmin(blockSize * oversamplingFactor, maxFrames); }
    // Prepared geometry: internal graph/padding frames, FIR latency in base frames.
    int internalGraphLatencySamples() const noexcept { return graphLatency; }
    int internalPaddingSamples() const noexcept { return oversamplingPadding.length; }
    double oversamplingFilterLatencySamples() const noexcept { return double(filterLatencyInternal) / oversamplingFactor; }
    enum class RmsMatchState { inactive, idle, requested, measuring, completed };
    enum class RmsMatchIssue { none, changed, nonfinite, clipping, silence, correctionRange, headroom, expired, stopped };
    enum class MatchMetric { rms = 0, shortTermLoudness = 1 };
    struct RmsMatch
    {
        RmsMatchIssue issue = RmsMatchIssue::none;
        MatchMetric metric = MatchMetric::rms;
        double referenceRms = 0, wetRms = 0, referencePeak = 0, wetPeak = 0, differenceDb = 0;
        double referenceLufs = -std::numeric_limits<double>::infinity();
        double wetLufs = -std::numeric_limits<double>::infinity();
        float wetTrimDb = 0, referenceTrimDb = 0;
        uint64_t generation = 0, measuredFrames = 0, settleFrames = 0, completedFrame = 0;
        bool finiteHistory = false;
    };
    // One main owner requests, reads, applies and resets. Audio alone writes the
    // result, published by completed/release and immutable until a new request.
    // RMS is a sample-window comparison, not LUFS or an opaque effect's settling
    // guarantee. Parameter and announced programme/non-parameter state changes
    // invalidate it; unannounced opaque edits still require the owner's
    // noteControlChange(). Notifications alone need not mean sound changed.
    bool requestRmsMatch() noexcept;
    // Optional ungated three-second stereo K-weighted comparison (EBU Tech
    // 3341 window); same aligned raw taps and safety checks as RMS. This is a
    // single captured window, not integrated loudness or a certified live meter.
    bool requestLoudnessMatch() noexcept;
    MatchMetric rmsMatchMetric() const noexcept { return requestedMetric.load(std::memory_order_acquire); }
    RmsMatchState rmsMatchState() const noexcept { return matchState.load(std::memory_order_acquire); }
    bool readRmsMatch(RmsMatch&) const noexcept;
    bool applyRmsMatch() noexcept;
    void resetRmsMatch() noexcept;
    float rmsMatchWetTrimDb() const noexcept;
    float rmsMatchReferenceTrimDb() const noexcept;
    // One main owner controls temporary single-channel in-place audition.
    // -1 returns the original mix. Prepared output-connected lanes only; legacy
    // persisted solo must be cleared first. Mute/gain/pan remain effective.
    // No session field changes; prepare/release reset the temporary selection.
    bool canAuditionChannel(int lane) const noexcept;
    bool setChannelAudition(int lane) noexcept;
    int channelAuditionLane() const noexcept { return auditionLane.load(std::memory_order_acquire); }
    bool setDifferenceAudition(bool enabled) noexcept;
    bool differenceAuditionActive() const noexcept { return differenceAudition.load(std::memory_order_relaxed); }
    // Call for every host control/state edit, including A->B->A, before writing
    // gain/pan/mute/solo/outputConnected/bypass/protection, source/node gain or host mix,
    // or restoring opaque plugin state.
    // Parameter listener callbacks may call this from any thread; atomics only.
    void noteControlChange() noexcept;
    // Diagnostic observation only; never resets or acknowledges control edits.
    uint64_t controlChangeGeneration() const noexcept { return controlGeneration.load(std::memory_order_acquire); }
    // Main control owner; finite -60..18 dB only. Slot lane=-1 means MASTER.
    // These trims do not alter routing, latency, or plugin/bypass state.
    bool setSourceGainDb(float) noexcept;
    bool setNodeGainDb(int lane, size_t slot, float) noexcept;
    // Main control owner; finite 0..1 only. lane=-1 means MASTER. The plugin
    // keeps running at 0, and its latency/output trim are retained.
    bool setHostMix(int lane, size_t slot, float value) noexcept;
    // Stopped/released authoring owner only. No MASTER index; invalid/busy
    // requests leave the graph unchanged. Preserves mute/solo/gain/plugin state.
    bool setLaneOutputConnected(size_t index, bool connected) noexcept;
    // Stopped/released only. Query inspects declared stereo buses without asking
    // a provider to trial-change them; the fresh candidate verifies acceptance.
    // An enabled missing instance may be disabled after unplugging its cables.
    bool canExternalSidechain(int lane, size_t slot) const;
    juce::String setExternalSidechain(int lane, size_t slot, bool enabled);
    static constexpr const char* inputMachineId = "INPUT";
    static constexpr const char* outputMachineId = "OUTPUT";
    static constexpr const char* sumMachineId = "MIX";
    struct RouteEndpoint
    {
        juce::String id, displayName;
        int lane = -2, slot = -1;
        PatchGraph::Kind kind = PatchGraph::Kind::processor;
        int inputPorts = 1;
        // Optional resident pre-insert SUM owned by this channel fader. The
        // SUM is a separate real endpoint, never another lane or control.
        juce::String inputEndpoint;
    };
    struct RouteConnection
    {
        juce::String source;
        int sourceChannel;
        juce::String destination;
        int destinationChannel;
        int inputPort = 0;
        bool operator==(const RouteConnection&) const = default;
    };
    // Read-only discovery never changes identities. Legacy connections describe
    // the current serial/parallel wiring; schema3 connections are authoritative.
    std::vector<RouteEndpoint> routingEndpoints() const;
    std::vector<RouteConnection> routingConnections() const;
    bool hasExplicitRouting() const noexcept { return explicitRouting; }
    juce::String validateRoutingConnections(const std::vector<RouteConnection>&) const;
    // Stopped/released authoring only. Validation/allocation precede adoption;
    // invalid proposals retain processors, metadata and current connections.
    juce::String setRoutingConnections(const std::vector<RouteConnection>&);
    // Stopped/released authoring only. Atomically bind/remove one channel's
    // resident input SUM and adopt its explicit cables. Empty inputId removes
    // the binding; rejected IDs/topologies preserve records and connections.
    // A non-void presentation is validated and adopted in the same transaction.
    juce::String setMixerInputRouting(int lane, const juce::String& inputId,
                                     const std::vector<RouteConnection>&,
                                     const juce::var& newPresentation = {});
    // Stopped/released owner only. Restore slot-order serial/parallel wiring
    // without replacing processors or tuning. Default reconnects every lane;
    // cable undo passes false to retain existing branch connection switches.
    juce::String restoreAutomaticRouting(bool reconnectOutputs = true);
    // Remove only deleted endpoints' cables. Added/copied machines remain
    // unplugged; reorder/transfer retain their original instance connections.
    juce::String reconcileRoutingAfterStructureEdit();
    // Immutable between successful prepare and release. Conservative audio
    // dependency for stable controls/aligned phases, not automation history,
    // plugin settling time, PDC, or eligibility for the current v4 handoff.
    PreparedInputHistory preparedInputHistory() const noexcept { return inputHistory; }
    void release();
    void process(const float *const *input, int inputChannels, float *const *output, int outputChannels,
                 int frames) noexcept;
    void stop();
    juce::String loadSession(const juce::var &, PluginLibrary &);
    struct RestoreRequirements
    {
        std::vector<std::vector<bool>> lanes;
        std::vector<bool> master;
    };
    // Stopped/released authoring only. Reject host-detectable restoration
    // failures for slots that were working when the snapshot was captured.
    // Already-missing slots remain recoverable without a second plugin load.
    juce::String restoreSession(const juce::var&, PluginLibrary&, const RestoreRequirements&);
    // Stopped/released authoring only. Independent stateful instances; new
    // parallel copy starts muted/non-solo. Original instances stay in place.
    juce::String duplicateLane(size_t index, PluginLibrary&);
    // Stopped/released authoring only. Copy one healthy machine into the target
    // storage lane (-1 MASTER), with independent state and a fresh instance ID.
    // Existing cables stay intact; implicit routing is frozen before append so
    // the new machine remains unplugged. newId is written only after adoption.
    juce::String duplicateSlot(int sourceLane, size_t sourceSlot, int targetLane, PluginLibrary&, juce::String* newId = nullptr);
    // Non-realtime move to another lane's end. -1 denotes MASTER. Keeps the
    // same slot/processor and document record; no reload or state conversion.
    juce::String transferSlot(int sourceLane, size_t slot, int targetLane);
    // Missing third-party slot only; exact native identity, explicit new locator.
    static bool canRelink(const Slot&, const PluginRecord&);
    juce::String relinkSlot(int lane, size_t slot, const PluginRecord&, PluginLibrary&);
    juce::String setMissingSlotExcluded(int lane, size_t number, bool excluded);
    // Main owner metadata only; rename requires stopped/released authoring.
    // Loading preserves legacy long names; new edits are nonempty and <=80 chars.
    const juce::String& sessionTitle() const noexcept { return sessionName; }
    bool renameSession(const juce::String&);
    juce::var session(juce::String *error = nullptr);
    // Non-audio cabinet view metadata. Moving/switching views never alters the graph.
    juce::var presentation() const;
    uint64_t cabinetPresentationRevision() const noexcept { return presentationRevision; }
    bool setPresentation(const juce::var&);
    // Stopped authoring owner only. Fresh serialization using the same producer
    // and session limit as save, without publishing the candidate. index=-1 adds.
    // Additions may use machineStorage::newLane: preview one unconnected
    // hidden storage lane in the temporary document, without changing this graph.
    juce::var previewSlotEdit(int lane, int index, Slot& candidate, juce::String* error = nullptr);
    // Worker main thread only: immutable graph, real post-request successful
    // process/output fence established by DspWorker. running is NOT that fence.
    juce::var workerSession(juce::String *error = nullptr);
    bool hasMissing() const;
    bool hasBlockingMissing() const;
    bool needsReprepare() const;
    bool repreparePending() const;
    // Audio-safe failure predicate; diagnostics below may allocate a string.
    bool hasPluginFailure() const noexcept;
    juce::String pluginFailure() const;
    void addLane();
    std::vector<std::unique_ptr<Lane>> lanes;
    Lane master{"MASTER"};
    std::atomic<float> inputPeak{0}, outputPeak{0};
    AudioPeakEnvelope inputDisplayPeak, outputDisplayPeak, sourceDisplayPeak;
    // INPUT trim affects the processed graph only; raw inputPeak and the
    // aligned original reference remain before this trim. sourcePeak is after.
    std::atomic<float> sourceGainDb{0}, sourcePeak{0};
    std::atomic<bool> running{false}, clipped{false}, protection{true};
    // Temporary whole-chain audition; reset by prepare and never saved.
    std::atomic<bool> referenceInput{false};
    std::atomic<uint64_t> oversizedBlocks{0}, nonFiniteSamples{0};
    double rate = 48000;
    int blockSize = 256, pdcLatency = 0;
    // Passive legacy schema1 device hints; no device is enumerated or opened.
    juce::String selectedInput, selectedOutput, selectedBackend;

  private:
    bool nodeTimingEnabled = false;
    void clearDisplayPeaks() noexcept;
    friend juce::var runPatchProductionTests(); // Offline legacy PCM comparison only.
    struct MatchLaneControls
    {
        float gainDb = 0, pan = 0;
        bool mute = false, solo = false, outputConnected = true;
        size_t slots = 0;
        std::array<bool, maxSlots> bypass{};
        std::array<float, maxSlots> nodeGainDb{};
        std::array<float, maxSlots> hostMix{};
        std::array<const juce::AudioProcessor*, maxSlots> processors{};
        bool operator==(const MatchLaneControls&) const = default;
    };
    struct MatchControls
    {
        size_t laneCount = 0;
        bool protection = true;
        float sourceGainDb = 0;
        std::array<MatchLaneControls, maxLanes + 1> lanes{};
        bool operator==(const MatchControls&) const = default;
    };
    MatchControls matchControls() const noexcept;
    bool requestMatch(MatchMetric) noexcept;
    void beginRmsMatch() noexcept;
    void finishRmsMatch(RmsMatchIssue, uint64_t completedFrame) noexcept;
    void measureRmsFrame(double referenceEnergy, double wetEnergy, double referencePeak, double wetPeak,
                         double referenceWeightedEnergy, double wetWeightedEnergy, uint64_t frame) noexcept;
    float matchDifferenceTarget() const noexcept;
    std::vector<std::weak_ptr<SlotParameterObservation>> matchObservations;
    std::atomic<RmsMatchState> matchState{RmsMatchState::inactive};
    std::atomic<MatchMetric> requestedMetric{MatchMetric::rms};
    std::atomic<uint64_t> controlGeneration{0}, trimGeneration{0}, processedFrames{0};
    // Positive difference attenuates wet; negative difference attenuates reference.
    std::atomic<float> matchDifferenceDb{0};
    MatchControls requestedControls;
    MatchControls audioControls; // audio-owned between prepare/release
    uint64_t audioControlGeneration = 0;
    uint64_t requestedGeneration = 0;
    std::chrono::steady_clock::time_point matchRequestedAt{}; // main owner only
    RmsMatch matchResult;
    juce::SmoothedValue<float> wetMatchGain, referenceMatchGain;
    uint64_t matchSettleRemaining = 0, matchCaptureFrames = 0;
    double measuredReferenceEnergy = 0, measuredWetEnergy = 0;
    double measuredReferenceWeightedEnergy = 0, measuredWetWeightedEnergy = 0;
    KWeightingStereo matchReferenceWeighting, matchWetWeighting;
    bool matchCapturing = false, matchBlockNonfinite = false, matchInputOverloaded = false;
    juce::var captureSession(juce::String* error);
    juce::String loadSessionImpl(const juce::var&, PluginLibrary&, const RestoreRequirements*);
    void processSlot(Slot&, juce::AudioBuffer<float>&, int) noexcept;
    juce::String preparePatch();
    juce::String prepareExplicitPatch();
    static void processPatchNode(void*, int, juce::AudioBuffer<float>&, int) noexcept;
    struct PatchOwner { Slot* slot = nullptr; Lane* strip = nullptr; };
    PatchGraph patch;
    std::vector<PatchOwner> patchOwners;
    std::vector<Lane*> patchSoloLanes; // Prepared output-connected strips only.
    std::array<int, maxLanes> preparedAuditionIndices{};
    std::atomic<int> auditionLane{-1};
    int audioAuditionIndex = -1; // Snapshot once per base block, reused by oversampling partitions.
    std::vector<PatchGraph::Node> preparedRouteNodes;
    std::vector<PatchGraph::Connection> preparedRouteCables;
    std::vector<RouteConnection> explicitConnections;
    juce::var routingRecord;
    bool explicitRouting = false;
    int preparedRouteSink = 0;
    bool patchAnySolo = false; // Audio-owned snapshot, once per block.
    juce::String prepareLane(Lane &, double, int);
    juce::String prepareInputHistory();
    juce::String prepareOversampling();
    void processWetGraph(int frames) noexcept;
    PreparedInputHistory inputHistory;
    int oversamplingFactor = 1;
    int graphLatency = 0, filterLatencyInternal = 0;
    std::unique_ptr<juce::dsp::Oversampling<float>> oversampler;
    Delay oversamplingPadding;
    juce::AudioBuffer<float> source;
    juce::SmoothedValue<float> sourceGain;
    juce::AudioBuffer<float> reference;
    Delay referenceDelay;
    std::atomic<bool> differenceAudition{false};
    juce::SmoothedValue<float> referenceMix;
    juce::SmoothedValue<float> differenceMix;
    OutputGuardMode outputGuardMode = OutputGuardMode::hardClip;
    PeakLimiterKernel outputGuard;
    juce::AudioBuffer<float> outputGuardWet, outputGuardDry;
    Delay outputGuardDryDelay;
    juce::SmoothedValue<float> outputGuardMix;
    juce::MidiBuffer midi;
    bool prepared = false;
    // Also covers a preparation attempt interrupted after some plugins activate.
    // prepared alone cannot express resource ownership on that failure path.
    bool resourcesLive = false;
    juce::var sessionRecord;
    uint64_t presentationRevision = 0;
    juce::String sessionName = "Untitled session";
};
juce::var runEngineTests();
juce::var runHostedTests(const juce::File &);
juce::var runPatchSessionTests();
} // namespace aura
