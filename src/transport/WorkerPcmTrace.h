#pragma once
#include "SharedTransport.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <bit>
#include <limits>
#include <vector>

namespace aura::transport
{
// Optional, worker-local first-prefix diagnostic. Main owner allocates before
// start and exports once after observing native thread exit. The processing
// thread only updates counters and copies into already constructed records.
class WorkerPcmTrace
{
public:
    WorkerPcmTrace() = default;
    ~WorkerPcmTrace() { if (nativeThread) CloseHandle(nativeThread); }
    WorkerPcmTrace(const WorkerPcmTrace&) = delete;
    WorkerPcmTrace& operator=(const WorkerPcmTrace&) = delete;

    void prepare(const juce::String& option, uint32_t rate, const juce::var& initialSession,
                 uint64_t generation, uint32_t latency, int factor) noexcept
    {
        if (option.isEmpty()) return;
        requested = true;
        selectedRate = rate;
        generationBefore = generationAfter = generation;
        preparedLatency = latency;
        oversampling = factor;
        if (option.length() > 2 || option.containsAnyOf("+- \t\r\n")
            || !option.containsOnly("0123456789") || option.getIntValue() < 1 || option.getIntValue() > 32)
        { failDiagnostic("Invalid AURA_WORKER_PCM_TRACE_SECONDS; expected integer 1..32."); return; }
        seconds = static_cast<uint32_t>(option.getIntValue());
        if (rate != 48000)
        { failDiagnostic("Worker PCM trace supports only an actual 48000 Hz graph."); return; }
        try
        {
            initialSessionJson = juce::JSON::toString(initialSession);
            capacityFrames = uint64_t(seconds) * 48000;
            records.resize(static_cast<size_t>((capacityFrames + frames - 1) / frames));
            enabled = true;
        }
        catch (...) { failDiagnostic("Cannot allocate worker PCM trace or retain its initial session."); }
    }

    bool isRequested() const noexcept { return requested; }
    bool isEnabled() const noexcept { return enabled; }

    // Main owner only, immediately after successful startThread(). JUCE's
    // running flag alone does not prove native thread/TLS exit.
    void retainNativeThread(DWORD threadId) noexcept
    {
        if (!requested || nativeThread) return;
        nativeThread = threadId ? OpenThread(SYNCHRONIZE, FALSE, threadId) : nullptr;
        if (!nativeThread)
            failDiagnostic("Cannot retain worker native thread for PCM export.", threadId ? GetLastError() : ERROR_INVALID_THREAD_ID);
    }

    // Processing thread only. Called for every validated consumed packet,
    // including one whose processing/publication subsequently fails.
    void observeInput(const Packet& input) noexcept
    {
        if (!observedPackets) firstConsumedSequence = input.sequence;
        ++observedPackets;
        observedFrames += input.count;
    }

    void observeGeneration(uint64_t generation) noexcept
    {
        if (generation != generationBefore) staticControls = false;
        generationAfter = generation;
    }

    // Called only after the normal output-ring push succeeds. A cap stops
    // retention permanently; later blocks can never replace the initial prefix.
    void published(const Packet& input, const Packet& output) noexcept
    {
        if (truncated) return;
        if (retainedPackets >= records.size() || input.count > capacityFrames - retainedFrames)
        { truncated = true; return; }
        auto& record = records[static_cast<size_t>(retainedPackets)];
        record.input = input;
        record.output = output;
        record.frameOffset = retainedFrames;
        ++retainedPackets;
        retainedFrames += input.count;
    }

    // Main owner only, after stopped-session save; finalGeneration/result were
    // captured before controls/editor teardown. A missing native exit skips export without
    // waiting, retrying, or delaying ordinary graph/session cleanup.
    void writeOnce(const juce::File& directory, DWORD workerPid, uint32_t ownerPid,
                   uint64_t finalGeneration, int workerResult) noexcept
    {
        if (!requested || attempted) return;
        attempted = true;
        observeGeneration(finalGeneration);
        if (!nativeThread)
        { failDiagnostic("Worker PCM export has no retained native thread."); return; }
        const auto waited = WaitForSingleObject(nativeThread, 0);
        if (waited != WAIT_OBJECT_0)
        { failDiagnostic("Worker PCM export skipped: native thread exit was not observed.", waited == WAIT_FAILED ? GetLastError() : ERROR_IO_PENDING); return; }
        if (directory == juce::File() || !directory.isDirectory())
        { failDiagnostic("Worker PCM export requires the existing owned live directory."); return; }
        HANDLE manifestFile = INVALID_HANDLE_VALUE;
        try
        {
            const auto stem = "worker-pcm-" + juce::String(workerPid);
            const auto pcmName = stem + ".f32";
            // Reserve the manifest first: an old manifest must never acquire a
            // newly created PCM sibling if its own CREATE_NEW would fail.
            const auto manifestPath = directory.getChildFile(stem + ".json");
            manifestFile = CreateFileW(manifestPath.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (manifestFile == INVALID_HANDLE_VALUE)
            { failDiagnostic("Worker PCM manifest reservation failed.", GetLastError()); return; }
            bool pcmComplete = false;
            if (enabled)
            {
                const auto error = writePcm(directory.getChildFile(pcmName));
                pcmComplete = error == ERROR_SUCCESS;
                if (error) failDiagnostic("Worker PCM file creation/write/flush/close failed.", error);
            }
            auto* data = new juce::DynamicObject;
            const juce::var manifest(data);
            const auto count = [&](const char* key, uint64_t value)
            { data->setProperty(key, juce::String(std::to_string(value))); };
            data->setProperty("schema", "aura-worker-pcm-v1");
            data->setProperty("sampleRate", juce::int64(selectedRate));
            data->setProperty("quantum", int(frames));
            data->setProperty("requestedSeconds", int(seconds));
            data->setProperty("preparedGraphLatencyFrames", juce::int64(preparedLatency));
            data->setProperty("oversamplingFactor", oversampling);
            data->setProperty("ownerPid", juce::int64(ownerPid));
            data->setProperty("workerPid", juce::int64(workerPid));
            data->setProperty("initialSessionJson", initialSessionJson);
            data->setProperty("pcmFile", pcmName);
            data->setProperty("encoding", "IEEE-float32-little-endian-interleaved-inputL-inputR-outputL-outputR");
            count("retainedPackets", retainedPackets); count("retainedFrames", retainedFrames);
            count("observedPackets", observedPackets); count("observedFrames", observedFrames);
            count("capacityPackets", records.size()); count("capacityFrames", capacityFrames);
            count("firstConsumedSequence", firstConsumedSequence);
            count("generationBefore", generationBefore); count("generationAfter", generationAfter);
            count("pcmBytesWritten", pcmBytesWritten);
            data->setProperty("truncated", truncated);
            data->setProperty("staticControls", staticControls);
            data->setProperty("nativeThreadExitObserved", true);
            data->setProperty("pcmComplete", pcmComplete);
            data->setProperty("workerResult", workerResult);
            data->setProperty("workerResultScope", "Processing result before editor teardown, graph release and stopped-session save; require the external final process exit result as well.");
            data->setProperty("diagnosticError", issue ? juce::String(issue) + (issueCode ? " Windows error " + juce::String(issueCode) : juce::String()) : juce::String());
            data->setProperty("complete", enabled && pcmComplete && !issue && !truncated && staticControls && workerResult == 0
                && retainedPackets > 0 && retainedPackets == observedPackets && retainedFrames == observedFrames);
            data->setProperty("publicationScope", "First consumed input prefix, retaining only validated worker inputs paired with successfully published output packets. All observed valid packets are counted, including unpublished failures and packets beyond capacity. No PDC removal, offset fit, normalization or omitted startup/warmup.");
            data->setProperty("claimLimit", "Worker input/output DSP integration for this initial session and static captured window only; shared production graph replay is not an independent algorithm oracle. Excludes SRC correctness, rendered selection, codec/DAC, calibrated latency, sound quality and uninstrumented timing. Any missing/capped/partial records or control change invalidates full-window qualification.");
            juce::Array<juce::var> packets;
            packets.ensureStorageAllocated(static_cast<int>(retainedPackets));
            for (uint64_t index = 0; index < retainedPackets; ++index)
            {
                const auto& record = records[static_cast<size_t>(index)];
                auto* packet = new juce::DynamicObject;
                packet->setProperty("sequence", juce::String(std::to_string(record.input.sequence)));
                packet->setProperty("count", int(record.input.count));
                packet->setProperty("inputFlags", juce::int64(record.input.flags));
                packet->setProperty("outputFlags", juce::int64(record.output.flags));
                packet->setProperty("frameOffset", juce::String(std::to_string(record.frameOffset)));
                packets.add(juce::var(packet));
            }
            data->setProperty("packets", juce::var(packets));
            const auto json = juce::JSON::toString(manifest);
            const auto error = closeFile(manifestFile, writeAll(manifestFile, json.toRawUTF8(), json.getNumBytesAsUTF8()));
            manifestFile = INVALID_HANDLE_VALUE;
            if (error) failDiagnostic("Worker PCM manifest creation/write/flush/close failed.", error);
        }
        catch (...)
        {
            if (manifestFile != INVALID_HANDLE_VALUE) CloseHandle(manifestFile);
            failDiagnostic("Worker PCM export allocation/serialization failed.");
        }
    }

private:
    struct Record { Packet input, output; uint64_t frameOffset = 0; };
    std::vector<Record> records;
    juce::String initialSessionJson;
    HANDLE nativeThread = nullptr;
    const char* issue = nullptr;
    DWORD issueCode = 0;
    uint32_t seconds = 0, preparedLatency = 0, selectedRate = 0;
    int oversampling = 1;
    uint64_t capacityFrames = 0, retainedPackets = 0, retainedFrames = 0, observedPackets = 0, observedFrames = 0;
    uint64_t firstConsumedSequence = 0, generationBefore = 0, generationAfter = 0, pcmBytesWritten = 0;
    bool requested = false, enabled = false, attempted = false, truncated = false, staticControls = true;

    void failDiagnostic(const char* message, DWORD error = 0) noexcept
    { if (!issue) { issue = message; issueCode = error; } }

    static DWORD writeAll(HANDLE file, const void* source, size_t bytes, uint64_t* total = nullptr) noexcept
    {
        const auto* data = static_cast<const char*>(source);
        while (bytes)
        {
            DWORD written = 0;
            const auto amount = static_cast<DWORD>(std::min<size_t>(bytes, 65536));
            if (!WriteFile(file, data, amount, &written, nullptr)) return GetLastError();
            if (!written) return ERROR_WRITE_FAULT;
            if (total) *total += written;
            data += written; bytes -= written;
        }
        return ERROR_SUCCESS;
    }
    static DWORD closeFile(HANDLE file, DWORD error) noexcept
    {
        if (!error && !FlushFileBuffers(file)) error = GetLastError();
        if (!CloseHandle(file) && !error) error = GetLastError();
        return error;
    }
    DWORD writePcm(const juce::File& path)
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559 && std::endian::native == std::endian::little);
        const HANDLE file = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        std::array<float, frames * 4> interleaved{};
        DWORD error = ERROR_SUCCESS;
        for (uint64_t index = 0; index < retainedPackets && !error; ++index)
        {
            const auto& record = records[static_cast<size_t>(index)];
            for (uint32_t sample = 0; sample < record.input.count; ++sample)
            {
                const auto at = size_t(sample) * 4;
                interleaved[at] = record.input.audio[0][sample];
                interleaved[at + 1] = record.input.audio[1][sample];
                interleaved[at + 2] = record.output.audio[0][sample];
                interleaved[at + 3] = record.output.audio[1][sample];
            }
            error = writeAll(file, interleaved.data(), size_t(record.input.count) * 4 * sizeof(float), &pcmBytesWritten);
        }
        return closeFile(file, error);
    }
};
}
