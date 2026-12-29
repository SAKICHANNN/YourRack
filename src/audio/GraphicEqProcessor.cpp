#include "GraphicEqProcessor.h"
#include "GraphicEqText.h"
#include "SampleRates.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <utility>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

namespace aura
{
namespace
{
constexpr std::size_t legacyHeaderBytes = 28, trimHeaderBytes = 32, phaseHeaderBytes = 36, fixedHeaderBytes = 40;
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559
    && sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(std::atomic<float>::is_always_lock_free);
static_assert(GraphicEqDesign::maxTaps == MatrixConvolver::maxIrSamples);
bool validMix(float value) noexcept { return std::isfinite(value) && value >= 0 && value <= 100; }
bool validTrim(float value) noexcept { return std::isfinite(value) && value >= -24 && value <= 12; }
bool titleValid(std::string_view title) noexcept
{
    if (title.empty()) return true;
    if (title.size() > GraphicEqProcessor::maxTitleBytes || title.find('\0') != std::string_view::npos
        || !juce::CharPointer_UTF8::isValidString(title.data(), int(title.size()))) return false;
    for (const auto c : title) if (static_cast<unsigned char>(c) < 32 || c == 127) return false;
    return true;
}
bool documentValid(const GraphicEqCurve& curve, std::string_view source, std::string_view title, std::string& error)
{
    if (!GraphicEqDesign::validate(curve, error)) return false;
    if (!titleValid(title)) { error = "GraphicEQ title must be single-line UTF-8, at most 4096 bytes."; return false; }
    if (!source.empty())
    {
        GraphicEqCurve parsed;
        if (!GraphicEqText::parse(source, parsed, error)) return false;
        if (!(parsed == curve)) { error = "GraphicEQ source text does not match its stored curve and preamp."; return false; }
    }
    return true;
}
void put32(std::vector<std::uint8_t>& bytes, std::uint32_t value)
{ for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (i * 8))); }
void put64(std::vector<std::uint8_t>& bytes, double value)
{
    const auto bits = std::bit_cast<std::uint64_t>(value);
    for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<std::uint8_t>(bits >> (i * 8)));
}
std::uint32_t word32(const std::uint8_t* bytes) noexcept
{
    return std::uint32_t{bytes[0]} | (std::uint32_t{bytes[1]} << 8)
        | (std::uint32_t{bytes[2]} << 16) | (std::uint32_t{bytes[3]} << 24);
}
double number64(const std::uint8_t* bytes) noexcept
{
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t{bytes[i]} << (i * 8);
    return std::bit_cast<double>(value);
}
}
struct GraphicEqProcessor::LiveState
{
    struct Request { GraphicEqCurve curve; std::string source; std::uint64_t generation = 0; };
    struct Candidate
    {
        Request request;
        GraphicEqDesign::Result designed;
        MatrixConvolver::PreparedKernel kernel;
        ScheduledStereoFir::Bank scheduledBank;
        std::string error;
    };
    LiveState(std::uint32_t rateIn, std::size_t tapsIn, PhaseMode phaseIn, std::string originalIn, bool scheduledIn)
        : rate(rateIn), taps(tapsIn), phase(phaseIn), scheduled(scheduledIn), originalSource(std::move(originalIn)) {}
    ~LiveState()
    {
        { std::lock_guard lock(mutex); stopping.store(true, std::memory_order_relaxed); }
        changed.notify_one();
        if (worker.joinable()) worker.join();
    }
    void dispatch()
    {
        if (!desired || designing || inFlight) return;
        try
        {
            std::lock_guard lock(mutex);
            job = std::move(desired); desired.reset(); designing = true;
            if (!worker.joinable()) worker = std::thread([this] { run(); });
            changed.notify_one();
        }
        catch (...) { designing = false; job.reset(); error = "Cannot start GraphicEQ background design."; }
    }
    void run() noexcept
    {
        for (;;)
        {
            std::optional<Request> request;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [this] { return stopping.load(std::memory_order_relaxed) || bool(job); });
                if (stopping.load(std::memory_order_relaxed)) return;
                request = std::move(job); job.reset();
            }
            std::unique_ptr<Candidate> result;
            try
            {
                result = std::make_unique<Candidate>(); result->request = std::move(*request);
                if (GraphicEqDesign::designFixed(result->request.curve, rate, taps, result->designed, result->error, phase, &stopping))
                {
                    if (scheduled)
                    {
                        if (!ScheduledStereoFir::prepareBank(result->designed.impulse, result->scheduledBank))
                            result->error = "GraphicEQ scheduled convolution preparation failed.";
                    }
                    else
                    {
                        MatrixConvolver::Matrix matrix;
                        matrix[0] = matrix[3] = result->designed.impulse;
                        matrix[1].assign(taps, 0); matrix[2].assign(taps, 0);
                        if (!MatrixConvolver::prepareKernel(matrix, result->kernel)) result->error = "GraphicEQ live convolution preparation failed.";
                    }
                }
            }
            catch (...) { result.reset(); }
            {
                std::lock_guard lock(mutex);
                completed = std::move(result); completionReady = true;
            }
        }
    }
    const std::uint32_t rate;
    const std::size_t taps;
    const PhaseMode phase;
    const bool scheduled;
    std::string originalSource, error;
    std::optional<Request> desired, job;
    std::unique_ptr<Candidate> active, inFlight, completed;
    std::thread worker;
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> stopping{false}, busy{false};
    std::atomic<Candidate*> pending{nullptr};
    std::atomic<std::uint64_t> accepted{0}, rejected{0};
    Candidate* rendering = nullptr; // Audio owner only.
    bool designing = false, completionReady = false; // completionReady protected by mutex.
    std::uint64_t requested = 0, audible = 0;
};

GraphicEqProcessor::GraphicEqProcessor(PhaseMode phaseMode) : authoredPhase(phaseMode)
{
    addParameter(mix = new juce::AudioParameterFloat("mix", "Wet mix (%)", 0.0f, 100.0f, 100.0f));
    addParameter(trim = new juce::AudioParameterFloat("trim", "Output trim (dB)", -24.0f, 12.0f, 0.0f));
}
GraphicEqProcessor::~GraphicEqProcessor() { releaseResources(); }
void GraphicEqProcessor::noteCurveChange() noexcept
{
    if (auto* counter = curveChanges.load(std::memory_order_acquire)) counter->fetch_add(1, std::memory_order_acq_rel);
}
bool GraphicEqProcessor::liveCurveEditPending() const noexcept
{ return live && live->busy.load(std::memory_order_acquire); }
std::uint64_t GraphicEqProcessor::audibleCurveGeneration() const noexcept { return live ? live->audible : 0; }
std::uint64_t GraphicEqProcessor::requestedCurveGeneration() const noexcept { return live ? live->requested : 0; }
const std::string& GraphicEqProcessor::liveCurveError() const noexcept
{ static const std::string empty; return live ? live->error : empty; }
bool GraphicEqProcessor::requestLiveCurve(const GraphicEqCurve& curve, std::string& error)
{
    error.clear();
    if (!live || !ready) { error = "GraphicEQ is not prepared for live editing."; return false; }
    if (!liveCurveEditingAvailable())
    { error = "Live curve edits are unavailable at this internal processing rate."; return false; }
    try
    {
        std::string source;
        if (!GraphicEqText::format(curve, source, error)) return false;
        if (live->requested == std::numeric_limits<std::uint64_t>::max())
        { error = "GraphicEQ live generation limit reached; stop before further edits."; return false; }
        LiveState::Request request{curve, std::move(source), live->requested + 1};
        live->desired = std::move(request); ++live->requested;
        live->error.clear(); live->busy.store(true, std::memory_order_release); stateSaved = false;
        noteCurveChange(); live->dispatch();
        live->busy.store(live->designing || bool(live->inFlight) || bool(live->desired), std::memory_order_release);
        if (!live->error.empty()) { error = live->error; return false; }
        return true;
    }
    catch (...) { error = "GraphicEQ live request allocation failed; audible curve retained."; return false; }
}
void GraphicEqProcessor::serviceLiveEdits()
{
    if (!live) return;
    if (live->inFlight)
    {
        const auto generation = live->inFlight->request.generation;
        if (live->accepted.load(std::memory_order_acquire) == generation)
        {
            auto& candidate = *live->inFlight;
            if (!liveEdited) liveOriginalSource.swap(live->originalSource);
            authored = std::move(candidate.request.curve); authoredSource = std::move(candidate.request.source);
            auto& result = candidate.designed;
            preparedCoefficients = std::move(result.impulse);
            gridErrorDb=result.maximumGridErrorDb; gridErrorHz=result.worstGridErrorHz; gridGainDb=result.maximumGridGainDb;
            criticalErrorDb=result.maximumCriticalErrorDb; criticalErrorHz=result.worstCriticalErrorHz;
            combinedErrorDb=result.maximumErrorDb; combinedErrorHz=result.worstErrorHz;
            const auto budget = preparedTaps + (GraphicEqDesign::isLinearPhase(authoredPhase) ? 1 : 0);
            fixedDesignMultiplier = budget / GraphicEqDesign::tapCount(engineRate, authoredPhase);
            liveEdited = true; stateSaved = false; live->audible = generation; live->error.clear();
            // Audio acknowledged the replacement after its final fade sample;
            // the old external bank can now be destroyed on this owner thread.
            live->active = std::move(live->inFlight);
        }
        else if (live->rejected.load(std::memory_order_acquire) == generation)
        { live->error = "GraphicEQ live transition was cancelled; audible curve retained."; live->inFlight.reset(); }
    }
    if (live->designing)
    {
        std::unique_ptr<LiveState::Candidate> candidate;
        bool completed = false;
        {
            std::lock_guard lock(live->mutex);
            if (live->completionReady)
            { candidate = std::move(live->completed); live->completionReady = false; completed = true; }
        }
        if (completed)
        {
            live->designing = false;
            if (!candidate) live->error = "GraphicEQ live design allocation failed; audible curve retained.";
            else if (!candidate->error.empty() || !(live->scheduled ? candidate->scheduledBank.isPrepared() : candidate->kernel.isPrepared()))
                live->error = std::move(candidate->error);
            else
            {
                live->inFlight = std::move(candidate);
                live->pending.store(live->inFlight.get(), std::memory_order_release);
            }
        }
    }
    if (ready) live->dispatch();
    live->busy.store(live->designing || bool(live->inFlight) || bool(live->desired), std::memory_order_release);
}
void GraphicEqProcessor::beginLiveBlock() noexcept
{
    if (!live) return;
    if (live->busy.load(std::memory_order_acquire)) noteCurveChange();
    if (!live->rendering)
        if (auto* candidate = live->pending.exchange(nullptr, std::memory_order_acq_rel))
        {
            const auto fadeFrames = std::size_t(std::ceil(engineRate * .020));
            if (scheduledRendering ? scheduledCore.beginTransition(candidate->scheduledBank, fadeFrames)
                                   : core.beginTransition(candidate->kernel, fadeFrames)) live->rendering = candidate;
            else live->rejected.store(candidate->request.generation, std::memory_order_release);
        }
}
void GraphicEqProcessor::endLiveBlock() noexcept
{
    if (live && live->rendering && (scheduledRendering
        ? !scheduledCore.transitionPending() && scheduledCore.activeBank() == &live->rendering->scheduledBank
        : !core.transitionPending() && core.activeKernel() == &live->rendering->kernel))
    {
        const auto generation = live->rendering->request.generation;
        live->rendering = nullptr;
        live->accepted.store(generation, std::memory_order_release);
        noteCurveChange();
    }
}
bool GraphicEqProcessor::setParameterPlain(const juce::String& id, float value)
{
    if (id == "mix" && validMix(value)) { *mix = value; return true; }
    if (id == "trim" && validTrim(value)) { *trim = value; return true; }
    return false;
}
bool GraphicEqProcessor::setPhaseMode(PhaseMode phaseMode, std::string& error)
{
    error.clear();
    if (!GraphicEqDesign::validPhase(phaseMode)) { error = errorText = "GraphicEQ phase mode is unsupported."; return false; }
    if (ready) { error = errorText = "Release GraphicEQ before changing its phase mode."; return false; }
    if (phaseMode != authoredPhase
        && (phaseMode == PhaseMode::shortLinearPhase || authoredPhase == PhaseMode::shortLinearPhase))
        fixedDesignMultiplier = 0;
    authoredPhase = phaseMode; stateSaved = false; cancelledOnRelease = false; errorText.clear(); return true;
}
bool GraphicEqProcessor::setCurve(const GraphicEqCurve& curve, std::string& error,
                                 std::string_view source, std::string_view title)
{
    error.clear();
    try
    {
        if (!GraphicEqDesign::validPhase(authoredPhase)) { error = errorText = "GraphicEQ phase mode is unsupported."; return false; }
        if (!documentValid(curve, source, title, error)) { errorText = error; return false; }
        GraphicEqCurve candidate = curve;
        std::string candidateSource(source), candidateTitle(title);
        releaseResources();
        authored = std::move(candidate); authoredSource = std::move(candidateSource); authoredTitle = std::move(candidateTitle);
        fixedDesignMultiplier = 0; liveEdited = false; liveOriginalSource.clear();
        cancelledOnRelease = false;
        configured = stateAccepted = true; stateSaved = false; errorText.clear(); return true;
    }
    catch (...) { error = errorText = "GraphicEQ document allocation failed; original curve retained."; return false; }
}
void GraphicEqProcessor::releaseResources()
{
    ready = false;
    serviceLiveEdits(); // Quiescent audio owner: retain its last completed edit.
    // Service first: the final audio block may have acknowledged its candidate
    // before the message owner saw it. Only remaining work is being cancelled.
    // A second release without a live state must not erase this outcome.
    if (live) cancelledOnRelease = liveCurveEditPending();
    core.release(); scheduledCore.release(); live.reset(); scheduledRendering = false;
    std::vector<float>{}.swap(preparedCoefficients);
    for (auto& history : dryHistory) history.clear();
    dryPosition = preparedTaps = preparedGroupDelay = historySamples = 0; engineRate = 0;
    gridErrorDb = gridErrorHz = gridGainDb = 0;
    criticalErrorDb = criticalErrorHz = combinedErrorDb = combinedErrorHz = 0;
    setLatencySamples(0);
}
void GraphicEqProcessor::reset()
{
    if (scheduledRendering) scheduledCore.reset(); else core.reset();
    if (live)
    {
        if (auto* candidate = live->pending.exchange(nullptr, std::memory_order_acq_rel))
            live->rejected.store(candidate->request.generation, std::memory_order_release);
        if (live->rendering)
        {
            live->rejected.store(live->rendering->request.generation, std::memory_order_release);
            live->rendering = nullptr;
        }
    }
    for (auto& history : dryHistory) std::fill(history.begin(), history.end(), 0.0f);
    dryPosition = 0;
    mixSmoothing.setCurrentAndTargetValue(wetMixPercent() / 100.0f);
    trimSmoothing.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(outputTrimDb()));
}
void GraphicEqProcessor::prepareToPlay(double sampleRate, int maximumExpectedFrames)
{
    releaseResources(); cancelledOnRelease = false; errorText.clear();
    if (preparationEpoch == std::numeric_limits<std::uint64_t>::max())
    { errorText = "GraphicEQ preparation lifetime limit reached; recreate the processor."; return; }
    ++preparationEpoch;
    if (!configured || !stateAccepted) { errorText = "GraphicEQ curve is unset or rejected."; return; }
    if (!GraphicEqDesign::validPhase(authoredPhase)) { errorText = "GraphicEQ phase mode is unsupported."; return; }
    if (!supportedInternalProcessingSampleRate(sampleRate)) { errorText = "GraphicEQ internal sample rate is unsupported."; return; }
    if (maximumExpectedFrames < 1 || maximumExpectedFrames > maxFrames) { errorText = "GraphicEQ block size is unsupported."; return; }
    if (!validMix(wetMixPercent())) { errorText = "GraphicEQ mix is invalid."; return; }
    if (!validTrim(outputTrimDb())) { errorText = "GraphicEQ output trim is invalid."; return; }
    try
    {
        GraphicEqDesign::Result designed;
        const auto selectedRate = static_cast<std::uint32_t>(sampleRate);
        // A stopped sample-rate change may exceed the saved relative budget.
        // Use the existing absolute cap, then retain the same strict fidelity
        // admission. Never reject a flat/admissible curve only for that product.
        const bool linear = GraphicEqDesign::isLinearPhase(authoredPhase);
        const auto fixedBudget = std::min(GraphicEqDesign::maxTaps,
            GraphicEqDesign::tapCount(selectedRate, authoredPhase) * fixedDesignMultiplier);
        const bool designedOk = fixedDesignMultiplier
            ? GraphicEqDesign::designFixed(authored, selectedRate,
                fixedBudget - (linear ? 1 : 0), designed, errorText, authoredPhase)
            : GraphicEqDesign::design(authored, selectedRate, designed, errorText, authoredPhase);
        gridErrorDb = designed.maximumGridErrorDb; gridErrorHz = designed.worstGridErrorHz; gridGainDb = designed.maximumGridGainDb;
        criticalErrorDb = designed.maximumCriticalErrorDb; criticalErrorHz = designed.worstCriticalErrorHz;
        combinedErrorDb = designed.maximumErrorDb; combinedErrorHz = designed.worstErrorHz;
        if (!designedOk)
        {
            if (designed.tapCount && !designed.qualityAccepted)
                errorText += " Try a lower internal processing rate; this curve may still be unrepresentable.";
            return;
        }
        if (!designed.qualityAccepted || !std::isfinite(designed.maximumErrorDb)
            || designed.maximumErrorDb > GraphicEqDesign::maximumErrorDb || designed.impulse.size() != designed.tapCount
            || designed.phaseMode != authoredPhase
            || designed.groupDelaySamples != (linear ? (designed.tapCount - 1) / 2 : 0))
        { errorText = "GraphicEQ FIR fidelity qualification failed; playback preparation refused."; return; }
        // Keep the established uniform path and its PCM at ordinary rates.
        // Higher-rate long FIRs use a complete, sample-aligned scheduled tail.
        scheduledRendering = selectedRate > 96000 && designed.impulse.size() > ScheduledStereoFir::headSamples;
        if (scheduledRendering)
        {
            if (!scheduledCore.prepare(designed.impulse) || !scheduledCore.isPrepared())
            { errorText = "GraphicEQ scheduled convolution preparation failed."; return; }
        }
        else
        {
            MatrixConvolver::Matrix matrix;
            matrix[0] = designed.impulse; matrix[3] = designed.impulse;
            matrix[1].assign(designed.impulse.size(), 0.0f); matrix[2].assign(designed.impulse.size(), 0.0f);
            if (!core.prepareLive(matrix) || !core.isPrepared()) { errorText = "GraphicEQ convolution preparation failed."; return; }
        }
        const auto totalLatency = MatrixConvolver::latencySamples + designed.groupDelaySamples;
        for (auto& history : dryHistory) history.assign(totalLatency, 0.0f);
        dryPosition = 0;
        mixSmoothing.reset(sampleRate, .02);
        mixSmoothing.setCurrentAndTargetValue(wetMixPercent() / 100.0f);
        trimSmoothing.reset(sampleRate, .02);
        trimSmoothing.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(outputTrimDb()));
        preparedTaps = designed.impulse.size();
        preparedGroupDelay = designed.groupDelaySamples;
        preparedCoefficients = std::move(designed.impulse);
        historySamples = std::max(MatrixConvolver::latencySamples + preparedTaps - 1, totalLatency);
        engineRate = selectedRate;
        live = std::make_unique<LiveState>(selectedRate, preparedTaps, authoredPhase, authoredSource, scheduledRendering);
        setLatencySamples(int(totalLatency)); ready = true;
    }
    catch (...) { releaseResources(); errorText = "GraphicEQ preparation allocation failed."; }
}
void GraphicEqProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const auto targetMix = wetMixPercent();
    const auto targetTrim = outputTrimDb();
    if (!ready || buffer.getNumChannels() != 2 || !validMix(targetMix) || !validTrim(targetTrim)) { buffer.clear(); return; }
    beginLiveBlock();
    mixSmoothing.setTargetValue(targetMix / 100.0f);
    trimSmoothing.setTargetValue(juce::Decibels::decibelsToGain(targetTrim));
    auto* left = buffer.getWritePointer(0); auto* right = buffer.getWritePointer(1);
    const auto frames = std::size_t(buffer.getNumSamples());
    for (std::size_t offset = 0; offset < frames;)
    {
        const auto count = std::min(std::size_t(maxFrames), frames - offset);
        for (std::size_t i = 0; i < count; ++i)
        {
            dryScratch[0][i] = dryHistory[0][dryPosition]; dryScratch[1][i] = dryHistory[1][dryPosition];
            const float l = left[offset + i], r = right[offset + i];
            dryHistory[0][dryPosition] = std::isfinite(l) ? l : 0.0f;
            dryHistory[1][dryPosition] = std::isfinite(r) ? r : 0.0f;
            if (++dryPosition == dryHistory[0].size()) dryPosition = 0;
        }
        if (scheduledRendering) scheduledCore.process(left + offset, right + offset, left + offset, right + offset, count);
        else core.process(left + offset, right + offset, left + offset, right + offset, count);
        for (std::size_t i = 0; i < count; ++i)
        {
            const float wet = mixSmoothing.getNextValue();
            const float outputGain = trimSmoothing.getNextValue();
            if (wet == 1.0f && outputGain == 1.0f) continue;
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                auto& sample = (channel == 0 ? left : right)[offset + i];
                if (wet != 1.0f)
                    sample = wet == 0.0f ? dryScratch[channel][i]
                        : float(double(wet) * sample + (1.0 - double(wet)) * dryScratch[channel][i]);
                // Unity retains the previous MIX path's exact float PCM.
                // One smoothed post-MIX gain serves both channels and both paths.
                if (outputGain != 1.0f) sample *= outputGain;
            }
        }
        offset += count;
    }
    endLiveBlock();
}
double GraphicEqProcessor::getTailLengthSeconds() const
{ return engineRate ? double(historySamples) / double(engineRate) : 0.0; }
void GraphicEqProcessor::getStateInformation(juce::MemoryBlock& destination)
{
    stateSaved = false; destination.reset(); errorText.clear();
    serviceLiveEdits();
    if (liveCurveEditPending()) { errorText = "GraphicEQ curve is still being designed or auditioned; save after adoption completes."; return; }
    try
    {
        const auto targetMix = wetMixPercent();
        const auto targetTrim = outputTrimDb();
        if (!configured || !stateAccepted || !validMix(targetMix) || !validTrim(targetTrim) || !GraphicEqDesign::validPhase(authoredPhase)
            || !documentValid(authored, authoredSource, authoredTitle, errorText))
        { if (errorText.empty()) errorText = "GraphicEQ state is unset or invalid."; return; }
        std::vector<std::uint8_t> bytes;
        const bool hasFixed = fixedDesignMultiplier != 0;
        const bool hasPhase = hasFixed || authoredPhase != PhaseMode::minimumPhase;
        const bool hasTrim = targetTrim != 0.0f;
        const auto headerBytes = hasFixed ? fixedHeaderBytes : hasPhase ? phaseHeaderBytes : hasTrim ? trimHeaderBytes : legacyHeaderBytes;
        bytes.reserve(headerBytes + authored.points.size() * 16 + authoredSource.size() + authoredTitle.size());
        bytes.insert(bytes.end(), {'G', 'Q', 'E', static_cast<std::uint8_t>(hasFixed ? '4' : hasPhase ? '3' : hasTrim ? '2' : '1')});
        put32(bytes, std::uint32_t(authored.points.size())); put64(bytes, authored.preampDb);
        put32(bytes, std::bit_cast<std::uint32_t>(targetMix));
        put32(bytes, std::uint32_t(authoredSource.size())); put32(bytes, std::uint32_t(authoredTitle.size()));
        if (hasTrim || hasPhase) put32(bytes, std::bit_cast<std::uint32_t>(targetTrim));
        if (hasPhase) put32(bytes, static_cast<std::uint32_t>(authoredPhase));
        if (hasFixed) put32(bytes, static_cast<std::uint32_t>(fixedDesignMultiplier));
        for (const auto& point : authored.points) { put64(bytes, point.frequencyHz); put64(bytes, point.gainDb); }
        bytes.insert(bytes.end(), authoredSource.begin(), authoredSource.end()); bytes.insert(bytes.end(), authoredTitle.begin(), authoredTitle.end());
        if (bytes.size() > maxStateBytes) { errorText = "GraphicEQ state exceeds its size limit."; return; }
        destination.replaceAll(bytes.data(), bytes.size()); stateSaved = true;
    }
    catch (...) { destination.reset(); errorText = "GraphicEQ state capture allocation failed."; }
}
void GraphicEqProcessor::setStateInformation(const void* data, int size)
{
    releaseResources(); cancelledOnRelease = false; configured = stateAccepted = stateSaved = false; errorText.clear();
    // Keep aliased old source/curve storage alive until parsing returns, while
    // removing it immediately from all authoritative processing/capture APIs.
    [[maybe_unused]] auto previousCurve = std::move(authored);
    [[maybe_unused]] auto previousSource = std::move(authoredSource);
    [[maybe_unused]] auto previousTitle = std::move(authoredTitle);
    authored = {}; authoredSource.clear(); authoredTitle.clear(); authoredPhase = PhaseMode::minimumPhase; *mix = 100.0f; *trim = 0.0f;
    fixedDesignMultiplier = 0; liveEdited = false; liveOriginalSource.clear();
    if (!data || size < int(legacyHeaderBytes) || size > int(maxStateBytes)) { errorText = "GraphicEQ state size is invalid."; return; }
    try
    {
        const auto bytes = std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(data), std::size_t(size));
        const bool hasFixed = std::memcmp(bytes.data(), "GQE4", 4) == 0;
        const bool hasPhase = hasFixed || std::memcmp(bytes.data(), "GQE3", 4) == 0;
        const bool hasTrim = hasPhase || std::memcmp(bytes.data(), "GQE2", 4) == 0;
        if (!hasTrim && std::memcmp(bytes.data(), "GQE1", 4)) { errorText = "GraphicEQ state version is unsupported."; return; }
        const auto headerBytes = hasFixed ? fixedHeaderBytes : hasPhase ? phaseHeaderBytes : hasTrim ? trimHeaderBytes : legacyHeaderBytes;
        if (bytes.size() < headerBytes) { errorText = "GraphicEQ state header is truncated."; return; }
        const auto count = word32(bytes.data() + 4), sourceLength = word32(bytes.data() + 20), titleLength = word32(bytes.data() + 24);
        const auto candidateMix = std::bit_cast<float>(word32(bytes.data() + 16));
        const auto candidateTrim = hasTrim ? std::bit_cast<float>(word32(bytes.data() + 28)) : 0.0f;
        const auto candidatePhase = hasPhase ? static_cast<PhaseMode>(word32(bytes.data() + 32)) : PhaseMode::minimumPhase;
        const auto candidateMultiplier = hasFixed ? word32(bytes.data() + 36) : 0;
        if (!count || count > GraphicEqDesign::maxPoints || sourceLength > GraphicEqText::maxTextBytes
            || titleLength > maxTitleBytes || !validMix(candidateMix) || !validTrim(candidateTrim)
            || !GraphicEqDesign::validPhase(candidatePhase)
            || (hasFixed && (candidateMultiplier < 1 || candidateMultiplier > GraphicEqDesign::maximumBudgetMultiplier(candidatePhase)
                || (candidateMultiplier & (candidateMultiplier - 1))))
            || headerBytes + std::size_t(count) * 16 + std::size_t(sourceLength) + titleLength != bytes.size())
        { errorText = "GraphicEQ state shape is invalid."; return; }
        GraphicEqCurve candidate; candidate.preampDb = number64(bytes.data() + 8); candidate.points.resize(count);
        for (std::size_t i = 0; i < count; ++i)
            candidate.points[i] = {number64(bytes.data() + headerBytes + i * 16), number64(bytes.data() + headerBytes + i * 16 + 8)};
        const auto textOffset = headerBytes + std::size_t(count) * 16;
        std::string candidateSource(reinterpret_cast<const char*>(bytes.data() + textOffset), sourceLength);
        std::string candidateTitle(reinterpret_cast<const char*>(bytes.data() + textOffset + sourceLength), titleLength);
        if (!documentValid(candidate, candidateSource, candidateTitle, errorText)) return;
        authored = std::move(candidate); authoredSource = std::move(candidateSource); authoredTitle = std::move(candidateTitle);
        authoredPhase = candidatePhase;
        fixedDesignMultiplier = candidateMultiplier;
        *mix = candidateMix; *trim = candidateTrim; configured = stateAccepted = true;
    }
    catch (...) { errorText = "GraphicEQ state restore allocation failed."; }
}
}
