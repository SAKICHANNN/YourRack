#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "SavedRackLoopbackProcessor.h"
#include "audio/PluginLibrary.h"
#include <juce_cryptography/juce_cryptography.h>
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <exception>
#include <vector>

namespace aura::measurement
{
namespace
{
constexpr uint32_t graphFrames = DigitalLoopback::graphFrames;
constexpr size_t maximumSnapshotBytes = 32u * 1024u * 1024u;
constexpr float maximumOutput = 0.01f;

struct FileHandle
{
    HANDLE value = INVALID_HANDLE_VALUE;
    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

bool normalizedHash(const std::string& expected, std::string& normalized)
{
    if (expected.size() != 64) return false;
    normalized.clear(); normalized.reserve(64);
    for (const auto ch : expected)
    {
        if (ch >= '0' && ch <= '9') normalized.push_back(ch);
        else if (ch >= 'a' && ch <= 'f') normalized.push_back(ch);
        else if (ch >= 'A' && ch <= 'F') normalized.push_back(char(ch - 'A' + 'a'));
        else return false;
    }
    return true;
}

bool readSnapshot(const std::filesystem::path& path, const std::string& expected,
    std::vector<std::byte>& bytes, std::string& digest, std::string& error)
{
    if (!path.is_absolute() || !normalizedHash(expected, digest))
    { error = "Saved-rack snapshot requires an absolute path and a 64-hex SHA-256."; return false; }
    FileHandle file;
    // Do not share writes or deletion while reading. Hash the actual bounded
    // bytes, rather than reopening by path between validation and JSON parse.
    file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file.value == INVALID_HANDLE_VALUE)
    { error = "Cannot open saved-rack snapshot: Win32 " + std::to_string(GetLastError()) + "."; return false; }
    LARGE_INTEGER length{};
    if (GetFileType(file.value) != FILE_TYPE_DISK || !GetFileSizeEx(file.value, &length)
        || length.QuadPart <= 0 || uint64_t(length.QuadPart) > maximumSnapshotBytes)
    { error = "Saved-rack snapshot must be a nonempty disk file no larger than 32 MiB."; return false; }
    bytes.resize(size_t(length.QuadPart));
    size_t offset = 0;
    while (offset < bytes.size())
    {
        const auto requested = DWORD(std::min<size_t>(bytes.size() - offset, 1024u * 1024u));
        DWORD read = 0;
        if (!ReadFile(file.value, bytes.data() + offset, requested, &read, nullptr)
            || !read || read > requested)
        { error = "Saved-rack snapshot could not be read completely."; return false; }
        offset += read;
    }
    std::byte extra{}; DWORD trailing = 0; LARGE_INTEGER finalLength{};
    if (!ReadFile(file.value, &extra, 1, &trailing, nullptr) || trailing
        || !GetFileSizeEx(file.value, &finalLength) || finalLength.QuadPart != length.QuadPart)
    { error = "Saved-rack snapshot length changed during the bounded read."; return false; }
    const auto actual = juce::SHA256(bytes.data(), bytes.size()).toHexString().toStdString();
    if (actual != digest)
    { error = "Saved-rack snapshot does not match its immutable SHA-256."; return false; }
    return true;
}

enum class Failure : uint32_t
{
    none, invalidBlock, invalidInput, geometryChanged, controlsChanged,
    reprepareRequested, pluginFailed, nonfiniteGraph, oversizedGraph,
    invalidOutput, unsafeOutput
};
static_assert(std::atomic<uint32_t>::is_always_lock_free);

const char* failureText(Failure value) noexcept
{
    switch (value)
    {
    case Failure::none: return "";
    case Failure::invalidBlock: return "Saved-rack processing requires two non-overlapping stereo planes and the prepared frame count.";
    case Failure::invalidInput: return "Saved-rack input contains non-finite samples.";
    case Failure::geometryChanged: return "Saved-rack prepared rate, block, latency or oversampling changed.";
    case Failure::controlsChanged: return "Saved-rack controls changed after preparation; the measurement is invalid.";
    case Failure::reprepareRequested: return "A saved-rack processor requested latency, restart or configuration re-preparation.";
    case Failure::pluginFailed: return "A saved-rack processor reported an audio processing failure.";
    case Failure::nonfiniteGraph: return "The saved graph reported non-finite audio; sanitized output cannot qualify the measurement.";
    case Failure::oversizedGraph: return "The saved graph reported an oversized processing block.";
    case Failure::invalidOutput: return "Saved-rack output contains non-finite samples.";
    case Failure::unsafeOutput: return "Saved-rack output exceeded the fixed 0.01 peak safety limit; no gain or setting was changed.";
    }
    return "Unknown saved-rack processing failure.";
}

class SavedRackLoopbackProcessor final : public LoopbackProcessor
{
public:
    explicit SavedRackLoopbackProcessor(DigitalLoopback::Timing timing) : sampleRate(timing.rate), nativeFrames(timing.block)
    {
        for (auto& channel : input) channel.resize(nativeFrames);
        for (auto& channel : output) channel.resize(nativeFrames);
    }
    bool initialise(const std::filesystem::path& path, const std::string& expected, std::string& error)
    {
        std::vector<std::byte> bytes; std::string digest;
        if (!readSnapshot(path, expected, bytes, digest, error)) return false;
        juce::var document;
        const auto parsed = juce::JSON::parse(juce::String::createStringFromData(bytes.data(), int(bytes.size())), document);
        if (parsed.failed() || !document.isObject())
        { error = "Saved-rack snapshot is not a JSON object: " + parsed.getErrorMessage().toStdString(); return false; }

        // Match DspWorker's validation of historical hints before replacing
        // their clock. loadSession still validates the complete graph/state.
        const auto originalAudio = document["audio"].clone();
        if (document["audio"].isObject())
        {
            const auto numericRange = [](const juce::var& value, double low, double high)
            {
                const double number = value;
                return (value.isDouble() || value.isInt() || value.isInt64())
                    && std::isfinite(number) && number >= low && number <= high;
            };
            if (!numericRange(document["audio"]["rate"], 8000, 384000)
                || !numericRange(document["audio"]["block"], 1, ProcessGraph::maxFrames))
            { error = "Invalid historical session audio clock / buffer."; return false; }
            document["audio"].getDynamicObject()->setProperty("rate", int(sampleRate));
            document["audio"].getDynamicObject()->setProperty("block", int(graphFrames));
        }
        graph.rate = sampleRate; graph.blockSize = int(graphFrames);
        const auto loaded = graph.loadSession(document, library);
        if (loaded.isNotEmpty()) { error = loaded.toStdString(); return false; }
        if (graph.hasBlockingMissing())
        { error = "Saved rack contains a missing processor or rejected state; no bypass fallback is permitted."; return false; }
        const auto prepared = graph.prepare(sampleRate, int(graphFrames));
        if (prepared.isNotEmpty()) { error = prepared.toStdString(); return false; }
        if (graph.pdcLatency < 0 || graph.pdcLatency > ProcessGraph::maxLatency
            || graph.rate != sampleRate || graph.blockSize != int(graphFrames))
        { error = "Saved-rack preparation returned invalid processing geometry."; return false; }
        latency = uint32_t(graph.pdcLatency); factor = uint32_t(graph.getOversamplingFactor());
        generation = graph.controlChangeGeneration();
        if (const auto problem = observedFailure(); problem != Failure::none)
        { error = failureText(problem); return false; }

        auto* details = new juce::DynamicObject;
        details->setProperty("schema", "yourrack-saved-rack-loopback-v1");
        details->setProperty("snapshotSha256", juce::String(digest));
        details->setProperty("snapshotBytes", juce::int64(bytes.size()));
        details->setProperty("sceneName", graph.sessionTitle());
        details->setProperty("preparedSampleRate", int(sampleRate));
        details->setProperty("preparedBlockFrames", int(graphFrames));
        details->setProperty("nativeBlockFrames", int(nativeFrames));
        details->setProperty("preparedLatencyFrames", int(latency));
        details->setProperty("oversamplingFactor", int(factor));
        details->setProperty("maximumOutputPeak", double(maximumOutput));
        details->setProperty("originalAudioHints", originalAudio);
        details->setProperty("historicalAudioHintsOverridden", originalAudio.isObject());
        details->setProperty("explicitRouting", graph.hasExplicitRouting());
        details->setProperty("outputGuardMode", graph.getOutputGuardMode() == ProcessGraph::OutputGuardMode::lookahead ? "lookahead" : "hardClip");
        int excluded = 0, active = 0;
        const auto count = [&](const Lane& lane)
        { for (const auto& slot : lane.slots) { excluded += slot->offlineExcluded ? 1 : 0; active += slot->processor ? 1 : 0; } };
        for (const auto& lane : graph.lanes) count(*lane);
        count(graph.master);
        details->setProperty("intentionallyExcludedMachines", excluded);
        details->setProperty("loadedProcessors", active);
        details->setProperty("scope", "Fresh saved ProcessGraph at the observed hardware rate in 256-frame quanta, including saved routing, MASTER and oversampling. Injection-to-return callback-stream measurement only; excludes Windows ingress, SystemRoute/worker queues, DAC and acoustics. Existing host restoration checks cannot attest opaque provider state semantics or undocumented internal changes.");
        metadata = juce::JSON::toString(juce::var(details), true).toStdString();
        // Private graph: the owner promises no mutation until ASIO quiesces.
        graph.running.store(true, std::memory_order_release);
        return true;
    }

    ~SavedRackLoopbackProcessor() override
    {
        // Caller must have joined/quiesced every callback before destruction.
        graph.running.store(false, std::memory_order_release);
        // ProcessGraph's destructor releases its live resources exactly once;
        // an unsuccessful factory must not release unprepared plugins again.
    }

    uint32_t latencyFrames() const noexcept override { return latency; }
    uint32_t oversamplingFactor() const noexcept override { return factor; }

    bool process(float* const stereo[2], uint32_t frames) noexcept override
    {
        if (failureCode.load(std::memory_order_acquire)) return silence(stereo, frames);
        if (!stereo || !stereo[0] || !stereo[1] || frames != nativeFrames)
            return fail(Failure::invalidBlock, stereo, frames);
        const auto left = reinterpret_cast<uintptr_t>(stereo[0]), right = reinterpret_cast<uintptr_t>(stereo[1]);
        if ((left < right ? right - left : left - right) < nativeFrames * sizeof(float))
            return fail(Failure::invalidBlock, stereo, frames);
        if (const auto problem = observedFailure(); problem != Failure::none) return fail(problem, stereo, frames);
        for (size_t channel = 0; channel < 2; ++channel)
            for (uint32_t n = 0; n < nativeFrames; ++n)
            {
                if (!std::isfinite(stereo[channel][n])) return fail(Failure::invalidInput, stereo, frames);
                input[channel][n] = stereo[channel][n];
            }
        for (uint32_t offset = 0; offset < nativeFrames; offset += graphFrames)
        {
            const float* source[2]{input[0].data() + offset, input[1].data() + offset};
            float* destination[2]{output[0].data() + offset, output[1].data() + offset};
            graph.process(source, 2, destination, 2, int(graphFrames));
            if (const auto problem = observedFailure(); problem != Failure::none) return fail(problem, stereo, frames);
            for (size_t channel = 0; channel < 2; ++channel)
                for (uint32_t n = 0; n < graphFrames; ++n)
                {
                    const auto value = destination[channel][n];
                    if (!std::isfinite(value)) return fail(Failure::invalidOutput, stereo, frames);
                    if (std::abs(value) > maximumOutput) return fail(Failure::unsafeOutput, stereo, frames);
                }
        }
        // Publish neither half if the second quantum fails validation.
        for (size_t channel = 0; channel < 2; ++channel)
            std::copy_n(output[channel].data(), nativeFrames, stereo[channel]);
        return true;
    }

    std::string metadataJson() const override { return metadata; }
    std::string failure() const override
    {
        auto reason = Failure(failureCode.load(std::memory_order_acquire));
        // Owner-only, after quiescence: also catch a final late notification.
        if (reason == Failure::none) reason = observedFailure();
        auto text = std::string(failureText(reason));
        if (reason == Failure::pluginFailed)
        {
            const auto detail = graph.pluginFailure();
            if (detail.isNotEmpty()) text += " " + detail.toStdString();
        }
        return text;
    }

private:
    Failure observedFailure() const noexcept
    {
        if (graph.rate != sampleRate || graph.blockSize != int(graphFrames)
            || graph.pdcLatency != int(latency) || graph.getOversamplingFactor() != int(factor)) return Failure::geometryChanged;
        if (graph.repreparePending()) return Failure::reprepareRequested;
        if (graph.hasPluginFailure()) return Failure::pluginFailed;
        if (graph.nonFiniteSamples.load(std::memory_order_relaxed)) return Failure::nonfiniteGraph;
        if (graph.oversizedBlocks.load(std::memory_order_relaxed)) return Failure::oversizedGraph;
        if (graph.controlChangeGeneration() != generation) return Failure::controlsChanged;
        return Failure::none;
    }
    bool silence(float* const stereo[2], uint32_t frames) const noexcept
    {
        if (stereo) for (size_t channel = 0; channel < 2; ++channel)
            if (stereo[channel]) std::fill_n(stereo[channel], std::min(frames, nativeFrames), 0.0f);
        return false;
    }
    bool fail(Failure reason, float* const stereo[2], uint32_t frames) noexcept
    {
        uint32_t expected = 0;
        failureCode.compare_exchange_strong(expected, uint32_t(reason), std::memory_order_release, std::memory_order_relaxed);
        return silence(stereo, frames);
    }

    // Reverse member destruction releases every processor before its library.
    PluginLibrary library;
    ProcessGraph graph;
    const uint32_t sampleRate, nativeFrames;
    DigitalLoopback::Stereo input, output;
    std::atomic<uint32_t> failureCode{0};
    uint32_t latency = 0, factor = 1;
    uint64_t generation = 0;
    std::string metadata;
};
}

std::unique_ptr<LoopbackProcessor> makeSavedRackLoopbackProcessor(
    const std::filesystem::path& path, const std::string& expectedSha256, DigitalLoopback::Timing timing, std::string& error)
{
    error.clear();
    if (!DigitalLoopback::Timing::supports(timing.rate, timing.block, true))
    { error = "Saved-rack measurement needs a supported nominal rate and a native buffer divisible by 256."; return {}; }
    try
    {
        auto processor = std::make_unique<SavedRackLoopbackProcessor>(timing);
        if (!processor->initialise(path, expectedSha256, error)) return {};
        return processor;
    }
    catch (const std::exception& exception)
    { error = "Cannot prepare saved-rack measurement: " + std::string(exception.what()); }
    catch (...) { error = "Cannot prepare saved-rack measurement: unknown owner-side exception."; }
    return {};
}
}
