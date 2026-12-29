#include "audio/PluginLibrary.h"
#include "audio/SpectralProcessor.h"
#include "audio/ColorProcessor.h"
#include "transport/WorkerProcess.h"
#include <cmath>
#include <numbers>

namespace aura
{
juce::var runMatrixIrWorkerTests(const juce::File&, const juce::File&);
juce::var runRateIntegrationTests(const juce::File& executable, const juce::File& evidence, bool highRatesOnly)
{
    juce::Array<juce::var> cases, observations; int failed = 0; bool allRecovered = true;
    auto check = [&](juce::String name, bool passed)
    { auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed); cases.add(juce::var(item)); failed += !passed; };
    const auto directory = evidence.getChildFile("rate-cases-" + juce::Uuid().toString());
    check("fresh rate evidence directory", directory.createDirectory().wasOk());
    auto await = [](auto predicate, DWORD limit = 3000)
    { const auto end = GetTickCount64() + limit; do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() < end); return false; };
    auto run = [&](ProcessGraph& initial, juce::String name, uint32_t rate, bool highpass, float gain, uint32_t latency = 0)
    {
        // A deliberately different stored audio rate must not replace the new route rate.
        initial.rate = rate == 44100 ? 96000 : 44100; initial.protection = false;
        const auto source = directory.getChildFile(name + ".aura"), saved = directory.getChildFile(name + "-saved.aura");
        check(name + " fixture session writes", source.replaceWithText(juce::JSON::toString(initial.session())));
        const auto original = source.loadFileAsString();
        transport::WorkerProcess worker;
        const bool launched = worker.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), rate);
        check(name + " actual owned graph worker launches", launched);
        const bool ready = launched && await([&] { const auto p = worker.poll().phase; return p == transport::WorkerProcess::Phase::ready || p == transport::WorkerProcess::Phase::failed; }, 12000)
            && worker.snapshot().phase == transport::WorkerProcess::Phase::ready;
        check(name + " selected rate acknowledged after real prepare", ready && worker.snapshot().sampleRate == rate
            && worker.channel()->sampleRate == rate && worker.channel()->preparedSampleRate == rate);
        if (latency) check(name + " actual worker measured latency", ready && worker.snapshot().latencyFrames == latency);
        bool processed = ready; double maximumError = 0, postPdcEnergy = 0;
        uint32_t index = 0, postPdcNonzeroFrames = 0;
        // First-order high-pass impulse has a rate-dependent pole. Keep tolerance
        // fixed: a worker accidentally prepared at48k fails44.1k/96k numerically.
        const double pole = double(rate) / (double(rate) + 2 * std::numbers::pi * 1000);
        uint64_t sequence = 0, dropped = 0; transport::Packet output{};
        std::vector<uint32_t> counts{1, 7, 17, 32};
        // Preserve the original minimum duration and keep actual nonzero PCM
        // beyond the larger prepared delay. The old 3129 frames would otherwise
        // test only startup zeros at 96/192k with 4096/8192-frame spectral PDC.
        const uint32_t delayedBlocks = latency ? std::max(12u, (latency + transport::frames - 1) / transport::frames + 4u) : 0;
        if (latency) counts.insert(counts.end(), delayedBlocks, transport::frames);
        for (uint32_t count : counts)
        {
            if (!processed) break;
            transport::Packet input{}; input.sequence = ++sequence; input.count = count;
            for (uint32_t n = 0; n < count; ++n)
            { input.audio[0][n] = highpass ? (index + n == 0 ? .2f : 0) : .2f; input.audio[1][n] = -input.audio[0][n]; }
            processed = transport::push(worker.channel()->input, input)
                && await([&] { return transport::renderAt(worker.channel()->output, sequence, output, dropped); });
            processed &= output.count == count;
            for (uint32_t n = 0; processed && n < count; ++n)
            {
                const uint32_t at = index + n;
                const double reference = highpass ? .2 * (at == 0 ? pole : (pole - 1) * std::pow(pole, at))
                    : at < latency ? 0 : .2 * gain;
                maximumError = std::max({maximumError, std::abs(output.audio[0][n] - reference), std::abs(output.audio[1][n] + reference)});
                if (latency && at >= latency)
                {
                    postPdcNonzeroFrames += output.audio[0][n] != 0 || output.audio[1][n] != 0;
                    postPdcEnergy += double(output.audio[0][n]) * output.audio[0][n]
                        + double(output.audio[1][n]) * output.audio[1][n];
                }
            }
            index += count;
        }
        check(name + " real samples use selected rate and variable block continuity", processed
            && index == 57 + delayedBlocks * transport::frames && maximumError < 2e-6 && !dropped);
        if (latency) check(name + " real delayed return includes nonzero post-PDC PCM", processed && index > latency
            && postPdcNonzeroFrames == index - latency && std::isfinite(postPdcEnergy) && postPdcEnergy > 0);
        const bool recovered = worker.stop(2000); allRecovered &= recovered;
        check(name + " exact owned child cleanup and normal exit", recovered && worker.snapshot().cleanupComplete
            && !worker.snapshot().forced && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 0);
        const auto snapshot = juce::JSON::parse(saved);
        check(name + " stopped snapshot records actual selected engine rate", snapshot.isObject() && int(snapshot["audio"]["rate"]) == int(rate));
        if (latency)
        {
            ProcessGraph recalled; PluginLibrary recallLibrary;
            check(name + " actual stopped effect state restores with exact bytes and PDC", recalled.loadSession(snapshot, recallLibrary).isEmpty()
                && !recalled.hasMissing() && recalled.prepare(rate, 256).isEmpty() && recalled.pdcLatency == int(latency)
                && snapshot["lanes"][0]["slots"][0]["state"].toString()
                    == juce::JSON::parse(original)["lanes"][0]["slots"][0]["state"].toString());
            recalled.release();
        }
        check(name + " original input content retained", source.loadFileAsString() == original);
        auto* observation = new juce::DynamicObject(); observation->setProperty("case", name); observation->setProperty("rate", int(rate));
        observation->setProperty("maxSampleError", maximumError); observation->setProperty("limit", 2e-6);
        observation->setProperty("expectedPdcFrames", int(latency)); observation->setProperty("processedFrames", int(index));
        observation->setProperty("postPdcNonzeroFrames", int(postPdcNonzeroFrames)); observation->setProperty("postPdcEnergy", postPdcEnergy);
        observation->setProperty("preparedRate", int(worker.snapshot().sampleRate)); observation->setProperty("cleanupComplete", recovered);
        observations.add(juce::var(observation));
    };
    PluginLibrary library;
    if (!highRatesOnly)
    {
    for (int factor : {4, 8}) for (uint32_t rate : audioSampleRates)
    {
        ProcessGraph source; const auto id = "harmonic-color-" + juce::String(factor) + "x";
        auto slot = library.builtin(id); auto* processor = dynamic_cast<ColorProcessor*>(slot->processor.get());
        check("multi-rate color provider exists " + id, processor != nullptr);
        if (!processor) continue;
        source.lanes[0]->slots.push_back(std::move(slot));
        run(source, id + "-" + juce::String(rate), rate, false, 1, factor == 4 ? 131u : 139u);
    }
    // Independent prepared-latency expectations; do not ask the DSP selector
    // to predict the same contract that the actual child worker must prove.
    constexpr std::array<std::array<uint32_t, 2>, 6> spectralCases{{
        {44100, 2048}, {48000, 2048}, {88200, 4096}, {96000, 4096}, {176400, 8192}, {192000, 8192}}};
    for (const auto& [rate, latency] : spectralCases)
    {
        ProcessGraph source; auto slot = library.builtin("spectral-resonance");
        auto* processor = dynamic_cast<SpectralProcessor*>(slot->processor.get());
        check("multi-rate builtin spectral exists", processor && processor->setParameterPlain("depth", 0)
            && processor->setParameterPlain("maxCut", 5));
        if (!processor) continue;
        source.lanes[0]->slots.push_back(std::move(slot));
        run(source, "spectral-" + juce::String(rate), rate, false, 1, latency);
    }
    }
    for (uint32_t rate : audioSampleRates)
    {
        if (highRatesOnly && rate < 352800) continue;
        ProcessGraph source; auto slot = library.builtin("High-pass");
        auto* processor = dynamic_cast<Builtin*>(slot->processor.get());
        check("rate-sensitive high-pass exists", processor != nullptr);
        if (!processor) continue;
        *processor->amount = 1000.0f; source.lanes[0]->slots.push_back(std::move(slot));
        run(source, "highpass-" + juce::String(rate), rate, true, 1);
        if (highRatesOnly)
        {
            ProcessGraph guard; guard.protection=false;
            check("high base rate refuses oversampling beyond internal384k ceiling " + juce::String(rate),
                guard.setOversamplingFactor(2).isEmpty() && guard.prepare(rate,256).isNotEmpty());
            check("same base rate prepares after explicit1x selection " + juce::String(rate),
                guard.setOversamplingFactor(1).isEmpty() && guard.prepare(rate,256).isEmpty()
                && guard.internalSampleRate()==rate);
            guard.release();
        }
    }
    if (highRatesOnly)
    {
        auto* result = new juce::DynamicObject(); result->setProperty("suite", "352.8/384 kHz actual offline worker");
        result->setProperty("count", cases.size()); result->setProperty("failed", failed); result->setProperty("cases", juce::var(cases));
        result->setProperty("observations", juce::var(observations)); result->setProperty("allRecovered", allRecovered);
        result->setProperty("hardwareStreamsStarted", false); return juce::var(result);
    }
    for (int mutation = 0; mutation < 5; ++mutation)
    {
        const juce::String names[]{"changed-declared", "changed-prepared", "changed-history-kind", "changed-coverage", "changed-latency"};
        const auto name = names[mutation];
        ProcessGraph initial; initial.protection = false;
        const auto source = directory.getChildFile(name + ".aura"), saved = directory.getChildFile(name + "-saved.aura");
        check(name + " failure session writes", source.replaceWithText(juce::JSON::toString(initial.session())));
        transport::WorkerProcess worker;
        const bool launched = worker.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer(), 48000);
        const bool ready = launched && await([&] { return worker.poll().phase == transport::WorkerProcess::Phase::ready; }, 12000);
        check(name + " actual worker starts with valid contract", ready);
        if (ready)
        {
            if (mutation == 0) worker.channel()->sampleRate = 44100;
            if (mutation == 1) worker.channel()->preparedSampleRate = 96000;
            if (mutation == 2) worker.channel()->historyKind = transport::HistoryKind::unknown;
            if (mutation == 3) worker.channel()->historySamples = worker.channel()->warmupCoverageSamples = 1;
            if (mutation == 4) {
                worker.channel()->latencySamples = 1;
                worker.channel()->historySamples = worker.channel()->warmupCoverageSamples = 1;
            }
        }
        const bool recovered = worker.stop(2000); allRecovered &= recovered;
        check(name + " runtime and stop preserve rate-contract error", ready && worker.snapshot().winError == ERROR_INVALID_DATA);
        check(name + " actual DSP worker rejects mutation and exits11", recovered && !worker.snapshot().forced
            && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 11);
        check(name + " fault cannot export successful snapshot", saved.existsAsFile() && saved.getSize() == 0);
    }
#if AURA_CONTROL_FORMAT_FIXTURES
    // The app may be staged outside the build tree to preserve an open UI.
    // Resolve fixture ownership from its compiled target path, as the graph
    // route integration suite does, rather than the executable's location.
    const auto clapFixture = juce::File(AURA_CLAP_FIXTURE_PATH);
    const auto build = clapFixture.getParentDirectory().getParentDirectory();
    for (const auto& format : {juce::String("vst3"), juce::String("lv2"), juce::String("clap")})
    {
        const auto bundle = format == "clap" ? clapFixture
            : build.getChildFile("AuraProbe_artefacts/Release/" + format.toUpperCase() + "/Aura Probe." + format);
        const auto descriptions = library.scan(bundle); check(format + " controlled plugin discovered", !descriptions.isEmpty());
        if (descriptions.isEmpty()) continue;
        for (uint32_t rate : audioSampleRates)
        {
            ProcessGraph source; auto slot = library.create(descriptions[0], rate, 256);
            check(format + " controlled instance creates at selected rate", slot->processor != nullptr);
            if (!slot->processor) continue;
            source.lanes[0]->slots.push_back(std::move(slot));
            run(source, format + "-" + juce::String(rate), rate, false, .5f);
        }
    }
#endif
    const auto matrixIr = runMatrixIrWorkerTests(executable, directory);
    if (const auto* source = matrixIr["cases"].getArray())
        for (const auto& item : *source) check("matrix-ir: " + item["name"].toString(), bool(item["passed"]));
    else check("matrix-ir result contains cases", false);
    allRecovered &= bool(matrixIr["allRecovered"]);
    auto* result = new juce::DynamicObject(); result->setProperty("suite", "actual multi-rate DSP worker");
    result->setProperty("count", cases.size()); result->setProperty("failed", failed); result->setProperty("cases", juce::var(cases));
    result->setProperty("observations", juce::var(observations)); result->setProperty("allRecovered", allRecovered);
    result->setProperty("matrixIrQualification", matrixIr);
    result->setProperty("hardwareStreamsStarted", false); return juce::var(result);
}
}
