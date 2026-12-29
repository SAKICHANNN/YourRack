#pragma once
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>

// File-only qualification of a static built-in graph, never an audio device.
inline int replayWorkerPcm(const juce::String& manifestPath, const juce::String& reportPath)
{
    const juce::File manifest(manifestPath), report(reportPath);
    if (!juce::File::isAbsolutePath(manifestPath) || !juce::File::isAbsolutePath(reportPath)
        || !manifest.existsAsFile() || manifest.getSize() > 64 * 1024 * 1024 || report.exists()) return 2;
    auto* object = new juce::DynamicObject;
    const juce::var result(object);
    object->setProperty("scope", "Actual worker input to fresh static built-in ProcessGraph output, same packet boundaries and indices. No PDC removal, fitted lag, gain or discarded startup. This is integration consistency, not independent algorithm, SRC, rendered selection, codec/DAC, sound quality, realtime deadline or total-latency qualification.");
    const auto finish = [&](const juce::String& error, bool passed)
    {
        object->setProperty("passed", passed); object->setProperty("error", error);
        if (!report.getParentDirectory().isDirectory() || !report.replaceWithText(juce::JSON::toString(result))) return 3;
        std::cout << juce::JSON::toString(result, true) << '\n';
        return passed ? 0 : 1;
    };
    const auto saved = juce::JSON::parse(manifest.loadFileAsString());
    if (!saved.isObject() || saved["schema"] != juce::var("aura-worker-pcm-v1")) return finish("Unsupported worker PCM manifest.", false);
    const auto integer = [](const juce::var& v, int low, int high)
    { return (v.isInt() || v.isInt64()) && juce::int64(v) >= low && juce::int64(v) <= high; };
    const auto number = [](const juce::var& v, uint64_t& out)
    {
        if (!v.isString()) return false;
        const auto text = v.toString().toStdString();
        if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) return false;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
        return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
    };
    if (!integer(saved["sampleRate"], 48000, 48000) || !integer(saved["quantum"], 256, 256)
        || !integer(saved["requestedSeconds"], 1, 32) || !integer(saved["workerResult"], 0, 0)
        || !saved["complete"].isBool() || !bool(saved["complete"])
        || !saved["pcmComplete"].isBool() || !bool(saved["pcmComplete"])
        || !saved["nativeThreadExitObserved"].isBool() || !bool(saved["nativeThreadExitObserved"])
        || saved["encoding"] != juce::var("IEEE-float32-little-endian-interleaved-inputL-inputR-outputL-outputR")
        || !saved["staticControls"].isBool() || !bool(saved["staticControls"])
        || !saved["truncated"].isBool() || bool(saved["truncated"])
        || !saved["diagnosticError"].isString() || !saved["diagnosticError"].toString().isEmpty()) return finish("Incomplete, changed, truncated or unsupported worker capture.", false);
    uint64_t retainedFrames{}, retainedPackets{}, observedFrames{}, observedPackets{}, capacityFrames{}, capacityPackets{}, before{}, after{}, first{}, pcmBytes{};
    if (!number(saved["retainedFrames"], retainedFrames) || !number(saved["retainedPackets"], retainedPackets)
        || !number(saved["observedFrames"], observedFrames) || !number(saved["observedPackets"], observedPackets)
        || !number(saved["capacityFrames"], capacityFrames) || !number(saved["capacityPackets"], capacityPackets)
        || !number(saved["generationBefore"], before) || !number(saved["generationAfter"], after)
        || !number(saved["firstConsumedSequence"], first) || first != 1
        || !number(saved["pcmBytesWritten"], pcmBytes) || pcmBytes != retainedFrames * 16
        || before != after || !retainedFrames || !retainedPackets || retainedFrames != observedFrames
        || retainedPackets != observedPackets || capacityFrames != uint64_t(int(saved["requestedSeconds"])) * 48000
        || capacityPackets != (capacityFrames + 255) / 256 || retainedFrames > capacityFrames || retainedPackets > capacityPackets)
        return finish("Invalid capture totals or control generation.", false);
    const auto* packets = saved["packets"].getArray();
    if (!packets || uint64_t(packets->size()) != retainedPackets || !saved["initialSessionJson"].isString()) return finish("Missing packet map or initial session.", false);
    const auto initial = saved["initialSessionJson"].toString();
    if (initial.getNumBytesAsUTF8() > 32 * 1024 * 1024) return finish("Oversized initial session.", false);
    const auto scene = juce::JSON::parse(initial);
    if (!scene.isObject() || !scene["lanes"].isArray() || !scene["master"].isObject()
        || !scene["audio"].isObject() || double(scene["audio"]["rate"]) != 48000
        || !integer(scene["audio"]["block"], 256, 256)) return finish("Invalid initial graph or effective processing clock.", false);
    const auto builtinsOnly = [](const juce::var& strip)
    {
        const auto* slots = strip["slots"].getArray();
        if (!slots) return false;
        for (const auto& slot : *slots)
        {
            if (!slot["builtin"].isString()) return false;
            const auto id = slot["builtin"].toString();
            if (id != "harmonic-color-4x" && id != "spectral-resonance" && id != "matrix-ir" && id != "peak-limiter") return false;
        }
        return true;
    };
    if (!builtinsOnly(scene["master"])) return finish("Replay currently admits the four built-in colour-space processors only.", false);
    for (const auto& strip : *scene["lanes"].getArray()) if (!builtinsOnly(strip)) return finish("External or unsupported processor; no plugin was loaded.", false);
    const auto pcmName = saved["pcmFile"].toString();
    if (!saved["pcmFile"].isString() || pcmName.isEmpty()
        || pcmName.containsAnyOf("/\\:") || !pcmName.endsWith(".f32")) return finish("Invalid same-directory PCM filename.", false);
    const auto pcm = manifest.getSiblingFile(pcmName);
    juce::MemoryBlock bytes;
    if (!pcm.existsAsFile() || pcm.getSize() != juce::int64(retainedFrames * 16) || !pcm.loadFileAsData(bytes)) return finish("PCM size does not cover exactly the packet map.", false);
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559 && std::endian::native == std::endian::little);
    // Validate the entire external packet map before executing the graph.
    uint64_t offset = 0, previous = 0;
    for (const auto& packet : *packets)
    {
        uint64_t sequence{}, frameOffset{};
        if (!number(packet["sequence"], sequence) || !number(packet["frameOffset"], frameOffset)
            || !integer(packet["count"], 1, 256) || !integer(packet["inputFlags"], 0, 0) || !integer(packet["outputFlags"], 0, 0)
            || frameOffset != offset || sequence != previous + 1 || uint64_t(int(packet["count"])) > retainedFrames - offset)
            return finish("Incomplete first-input prefix or invalid packet boundaries.", false);
        offset += uint64_t(int(packet["count"])); previous = sequence;
    }
    if (offset != retainedFrames) return finish("Packet frame sum differs from capture.", false);
    aura::PluginLibrary library;
    aura::ProcessGraph graph;
    graph.rate = 48000;
    auto error = graph.loadSession(scene, library);
    if (error.isEmpty()) error = graph.prepare(48000, 256);
    if (error.isNotEmpty()) return finish(error, false);
    if (!integer(saved["preparedGraphLatencyFrames"], 0, 262144) || graph.pdcLatency != int(saved["preparedGraphLatencyFrames"])
        || !integer(saved["oversamplingFactor"], 1, 8) || graph.getOversamplingFactor() != int(saved["oversamplingFactor"])) return finish("Prepared graph latency or oversampling differs.", false);
    graph.running.store(true, std::memory_order_release);
    std::array<std::array<float, 256>, 2> input{}, output{};
    const float* ins[]{input[0].data(), input[1].data()}; float* outs[]{output[0].data(), output[1].data()};
    const auto* raw = static_cast<const char*>(bytes.getData());
    double sumSquares = 0, maximum = 0, inputEnergy = 0, outputEnergy = 0;
    uint64_t mismatches = 0, frames = 0;
    for (const auto& packet : *packets)
    {
        const int count = int(packet["count"]);
        for (int n = 0; n < count; ++n) for (int channel = 0; channel < 2; ++channel)
        {
            float value{}; std::memcpy(&value, raw + (frames + uint64_t(n)) * 16 + uint64_t(channel) * 4, 4);
            if (!std::isfinite(value)) { graph.running.store(false); return finish("Nonfinite captured input.", false); }
            input[size_t(channel)][size_t(n)] = value; inputEnergy += double(value) * value;
        }
        graph.process(ins, 2, outs, 2, count);
        if (graph.pluginFailure().isNotEmpty() || graph.needsReprepare()) { graph.running.store(false); return finish("Replay graph processing failed or requested reprepare.", false); }
        for (int n = 0; n < count; ++n) for (int channel = 0; channel < 2; ++channel)
        {
            float actual{}; std::memcpy(&actual, raw + (frames + uint64_t(n)) * 16 + uint64_t(channel + 2) * 4, 4);
            const float expected = output[size_t(channel)][size_t(n)];
            if (!std::isfinite(actual) || !std::isfinite(expected)) { graph.running.store(false); return finish("Nonfinite captured or reference output.", false); }
            mismatches += std::bit_cast<uint32_t>(actual) != std::bit_cast<uint32_t>(expected);
            const double residual = double(actual) - expected;
            maximum = (std::max)(maximum, std::abs(residual)); sumSquares += residual * residual; outputEnergy += double(actual) * actual;
        }
        frames += uint64_t(count);
    }
    graph.running.store(false, std::memory_order_release);
    object->setProperty("comparedFrames", juce::String(std::to_string(frames)));
    object->setProperty("comparedSamples", juce::String(std::to_string(frames * 2)));
    object->setProperty("bitMismatchSamples", juce::String(std::to_string(mismatches)));
    object->setProperty("maximumAbsoluteResidual", maximum);
    object->setProperty("rmsResidual", std::sqrt(sumSquares / double(frames * 2)));
    object->setProperty("capturedInputEnergy", inputEnergy); object->setProperty("capturedOutputEnergy", outputEnergy);
    object->setProperty("preparedGraphLatencyFrames", graph.pdcLatency);
    return finish({}, mismatches == 0 && inputEnergy > 0 && outputEnergy > 0);
}
