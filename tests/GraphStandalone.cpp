#include "audio/PluginLibrary.h"
#include "audio/PluginDiscovery.h"
#include "audio/PatchGraph.h"
#include "audio/SpectralProcessor.h"
#include "audio/ColorProcessor.h"
#include "audio/ParametricEqProcessor.h"
#include "audio/CrossfeedProcessor.h"
#include "audio/IntuitiveProcessor.h"
#include <exception>
#include <iostream>
#include <numbers>
#include <optional>

namespace aura { juce::var runMatrixIrProcessorTests(); }
namespace aura { juce::var runOfflineMachineTests(); }
namespace aura { juce::var runMatrixIrRampTests(const juce::File&); }
namespace aura { juce::var runPatchProductionTests(); }
namespace aura { juce::var runPatchSessionTests(); }
namespace aura { juce::var runMatrixIrGraphTests(); }
namespace aura { juce::var runGraphHistoryTests(); }
namespace aura { juce::var runEqTextImportTests(); }
namespace aura { juce::var runGraphicEqGraphTests(); }
namespace aura { juce::var runFractionalAlignmentKernelTests(); juce::var runPrecisionAlignmentProcessorTests(); }
namespace aura { juce::var runPeakLimiterKernelTests(); juce::var runPeakLimiterProcessorTests(); }
namespace aura { juce::var runQShelfKernelTests(); }
namespace aura { juce::var runBandLimitTests(); }
namespace aura { juce::var runTruePeakMeterTests(); juce::var runStereoFieldTests(); juce::var runStereoFieldProcessorTests(); juce::var runStereoObservationTests(); juce::var runLoudnessMeterTests(); juce::var runLoudnessProcessorTests(); }

#if defined(JUCE_MODULE_AVAILABLE_juce_audio_devices) && JUCE_MODULE_AVAILABLE_juce_audio_devices
#error The standalone processing graph must not include the audio device module
#endif

namespace
{
struct Lifetime
{
    int prepares = 0, releases = 0, blocks = 0;
    bool active = false, fail = false;
    double rate = 0;
};
class Lifecycle final : public aura::EffectBase
{
  public:
    explicit Lifecycle(Lifetime& value) : state(value) {}
    const juce::String getName() const override { return "Graph lifecycle fixture"; }
    void prepareToPlay(double rate, int) override
    {
        ++state.prepares; state.active = true; state.rate = rate;
        if (state.fail) throw std::runtime_error("partial preparation fixture");
    }
    void releaseResources() override { ++state.releases; state.active = false; }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    { ++state.blocks; buffer.applyGain(0.5f); }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
  private:
    Lifetime& state;
};
void insert(aura::ProcessGraph& graph, Lifetime& lifetime)
{
    auto slot = std::make_unique<aura::Slot>();
    slot->processor = std::make_unique<Lifecycle>(lifetime);
    graph.lanes[0]->slots.push_back(std::move(slot));
}
class LayoutExpansion final : public aura::EffectBase
{
  public:
    int prepares = 0, blocks = 0;
    const juce::String getName() const override { return "Layout expansion fixture"; }
    bool isBusesLayoutSupported(const BusesLayout&) const override { return true; }
    bool expand() { return setBusesLayout({{juce::AudioChannelSet::quadraphonic()}, {juce::AudioChannelSet::stereo()}}); }
    void prepareToPlay(double, int) override { ++prepares; expand(); }
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override { ++blocks; }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
};
}

int main(int argc, char** argv)
{
    const bool matrixRamp = argc == 4 && juce::String::fromUTF8(argv[2]) == "--matrix-ramp-only";
    if (argc != 2 && argc != 3 && !matrixRamp) return 2;
    juce::ScopedJuceInitialiser_GUI initialiser; // CLAP state/timers require main-thread lifetime.
    if(argc==3 && juce::String::fromUTF8(argv[2])=="--fixed-eq-only")
    {
        const auto peq=aura::runParametricEqTests(),shelf=aura::runQShelfKernelTests();
        auto* report=new juce::DynamicObject();report->setProperty("parametric",peq);report->setProperty("shelf",shelf);
        report->setProperty("count",int(peq["count"])+int(shelf["count"]));
        report->setProperty("failed",int(peq["failed"])+int(shelf["failed"]));
        const juce::var result(report);
        return juce::File(juce::String::fromUTF8(argv[1])).replaceWithText(juce::JSON::toString(result)) && !int(result["failed"]) ? 0:1;
    }
    if (argc == 3 && juce::String::fromUTF8(argv[2]) == "--spectral-only")
    {
        const auto report = aura::runSpectralTests();
        return juce::File(juce::String::fromUTF8(argv[1])).replaceWithText(juce::JSON::toString(report)) && !int(report["failed"]) ? 0 : 1;
    }
    if (argc == 3 && juce::String::fromUTF8(argv[2]) == "--offline-machines-only")
    {
        const auto report = aura::runOfflineMachineTests();
        return juce::File(juce::String::fromUTF8(argv[1])).replaceWithText(juce::JSON::toString(report)) && !int(report["failed"]) ? 0 : 1;
    }
    if (matrixRamp || (argc == 3 && juce::String::fromUTF8(argv[2]) == "--matrix-ir-only"))
    {
        const auto report = matrixRamp ? aura::runMatrixIrRampTests(juce::File(juce::String::fromUTF8(argv[3]))) : aura::runMatrixIrProcessorTests();
        return juce::File(juce::String::fromUTF8(argv[1])).replaceWithText(juce::JSON::toString(report)) && !int(report["failed"]) ? 0 : 1;
    }
    if (argc==3 && juce::String::fromUTF8(argv[2])=="--true-peak-only")
    {
        const auto peak=aura::runTruePeakMeterTests(),limiter=aura::runPeakLimiterProcessorTests();
        auto* report=new juce::DynamicObject();report->setProperty("truePeakQualification",peak);
        report->setProperty("limiterQualification",limiter);
        const int failures=int(peak["failed"])+int(limiter["failed"]);report->setProperty("failed",failures);
        return juce::File(juce::String::fromUTF8(argv[1])).replaceWithText(juce::JSON::toString(juce::var(report))) && !failures ? 0 : 1;
    }
    juce::Array<juce::var> cases;
    int failed = 0;
    auto check = [&](const juce::String& name, bool ok, juce::var details = {})
    {
        auto* result = new juce::DynamicObject();
        result->setProperty("name", name); result->setProperty("passed", ok);
        if (!details.isVoid()) result->setProperty("details", std::move(details));
        cases.add(juce::var(result)); failed += !ok;
    };
    auto merge = [&](const juce::String& prefix, const juce::var& suite)
    {
        if (const auto* source = suite["cases"].getArray())
            for (const auto& item : *source) check(prefix + item["name"].toString(), bool(item["passed"]));
        else check(prefix + "valid result cases", false);
    };
    merge("graph: ", aura::runEngineTests());
    merge("patch routing: ", aura::runPatchGraphTests());
    merge("patch production: ", aura::runPatchProductionTests());
    merge("patch session: ", aura::runPatchSessionTests());
    const auto parametricQualification = aura::runParametricEqTests();
    merge("parametric EQ: ", parametricQualification);
    const auto eqTextQualification = aura::runEqTextImportTests();
    merge("EQ text import: ", eqTextQualification);
    const auto graphicEqQualification = aura::runGraphicEqGraphTests();
    merge("GraphicEQ graph: ", graphicEqQualification);
    merge("fractional alignment kernel: ", aura::runFractionalAlignmentKernelTests());
    merge("precision alignment processor: ", aura::runPrecisionAlignmentProcessorTests());
    const auto limiterQualification = aura::runPeakLimiterKernelTests();
    merge("peak limiter kernel: ", limiterQualification);
    merge("peak limiter processor: ", aura::runPeakLimiterProcessorTests());
    const auto stereoFieldQualification=aura::runStereoFieldTests();
    merge("stereo field kernel: ",stereoFieldQualification);
    merge("stereo field processor: ",aura::runStereoFieldProcessorTests());
    const auto stereoObservationQualification=aura::runStereoObservationTests();
    merge("stereo observation: ",stereoObservationQualification);
    merge("loudness kernel: ",aura::runLoudnessMeterTests());
    merge("loudness processor: ",aura::runLoudnessProcessorTests());
    const auto truePeakQualification = aura::runTruePeakMeterTests();
    merge("true peak estimator: ", truePeakQualification);
    const auto qShelfQualification = aura::runQShelfKernelTests();
    merge("Q shelf kernel: ", qShelfQualification);
    const auto bandLimitQualification = aura::runBandLimitTests();
    merge("Band limit: ", bandLimitQualification);
    merge("crossfeed: ", aura::runCrossfeedTests());
    merge("spectral: ", aura::runSpectralTests());
    const auto colorQualification = aura::runColorTests();
    merge("color: ", colorQualification);
    const auto matrixIrQualification = aura::runMatrixIrProcessorTests();
    merge("matrix-ir: ", matrixIrQualification);
    const auto matrixIrGraphQualification = aura::runMatrixIrGraphTests();
    merge("matrix-ir graph: ", matrixIrGraphQualification);
    const auto historyQualification = aura::runGraphHistoryTests();
    merge("history: ", historyQualification);

    aura::PluginLibrary library;
    {
        constexpr int blockSize = 256, outputRate = 48000;
        aura::ProcessGraph authored;
        authored.protection = false;
        auto slot = library.builtin("intuitive-voicing");
        auto* effect = slot ? dynamic_cast<aura::IntuitiveProcessor*>(slot->processor.get()) : nullptr;
        if (effect && effect->setParameterPlain("ambience", 1.f))
            authored.lanes.front()->slots.push_back(std::move(slot));
        const auto scene = authored.session();

        const auto lateColour = [&](int factor) -> std::optional<double>
        {
            aura::ProcessGraph graph;
            if (authored.lanes.front()->slots.empty() || graph.loadSession(scene, library).isNotEmpty()
                || graph.setOversamplingFactor(factor).isNotEmpty() || graph.prepare(outputRate, blockSize).isNotEmpty())
                return {};
            const auto* restored = dynamic_cast<aura::IntuitiveProcessor*>(graph.lanes.front()->slots.front()->processor.get());
            if (!restored || restored->preparedSampleRate() != outputRate * factor || restored->settings()[7] != 1.f)
                return {};

            // Allow for resampling filter support around the first late reflection,
            // while leaving a gap before the second delay line arrives at 37.1 ms.
            const int start = graph.pdcLatency + int(.028 * outputRate);
            const int end = graph.pdcLatency + int(.036 * outputRate);
            constexpr std::array<double, 2> frequencies{500., 8000.};
            std::array<double, 2> real{}, imaginary{};
            std::array<float, blockSize> left{}, right{}, outLeft{}, outRight{};
            const float* input[]{left.data(), right.data()};
            float* output[]{outLeft.data(), outRight.data()};
            left[0] = right[0] = .25f;
            for (int position = 0; position < end; position += blockSize)
            {
                graph.process(input, 2, output, 2, blockSize);
                left[0] = right[0] = 0.f;
                for (int offset = std::max(0, start - position); offset < std::min(blockSize, end - position); ++offset)
                    for (size_t band = 0; band < frequencies.size(); ++band)
                    {
                        const auto angle = 2. * std::numbers::pi * frequencies[band] * (position + offset - start) / outputRate;
                        real[band] += outLeft[offset] * std::cos(angle);
                        imaginary[band] += outLeft[offset] * std::sin(angle);
                    }
            }
            const auto low = std::hypot(real[0], imaginary[0]), high = std::hypot(real[1], imaginary[1]);
            if (graph.hasPluginFailure() || graph.nonFiniteSamples.load() || !std::isfinite(low)
                || !std::isfinite(high) || low <= 1e-5 || high <= 1e-5) return {};
            return 20. * std::log10(high / low);
        };

        const auto reference = lateColour(1);
        check("saved ambience rack produces the expected late reflection at 48 kHz",
              reference && std::abs(*reference + 2.6053391327) < 1e-4,
              reference ? juce::var(*reference) : juce::var());
        for (int factor : {2, 4, 8})
        {
            const auto measured = lateColour(factor);
            const auto delta = measured && reference ? std::optional(*measured - *reference) : std::nullopt;
            check("saved ambience rack keeps late reflection colour at " + juce::String(factor) + "x",
                  delta && std::abs(*delta) < .55, delta ? juce::var(*delta) : juce::var());
        }
    }
    const auto discoveryFixture = juce::File(juce::String::fromUTF8(argv[1])).getParentDirectory().getChildFile("provider-discovery-fixture");
    const auto pluginBundle = discoveryFixture.getChildFile("Boundary.vst3");
    const bool fixtureCreated = pluginBundle.createDirectory().wasOk()
        && pluginBundle.getChildFile("Nested.clap").replaceWithText("Discovery fixture only; not a plugin binary.");
    const auto discovered = aura::discoverPluginFolder(discoveryFixture);
    check("discovery never descends into disabled or enabled plugin bundles", fixtureCreated
        && int(discovered["visitedEntries"]) == 1 && discovered["paths"].isArray()
        && discovered["paths"].getArray()->size() == (aura::pluginFormatEnabled("VST3") ? 1 : 0));
    const auto locations = aura::windowsPluginLocations("C:/Local", "C:/Roaming", "C:/Common", "C:/App", {}, {});
    bool onlyEnabledLocations = true;
    for (const auto& location : locations) onlyEnabledLocations &= aura::pluginFormatEnabled(location.format);
    check("discovery locations advertise only compiled providers", onlyEnabledLocations
        && locations.size() == unsigned(3 * JUCE_PLUGINHOST_VST3 + 2 * JUCE_PLUGINHOST_LV2 + 2 * AURA_ENABLE_CLAP));
    for (const juce::String format : {"VST3", "LV2", "CLAP"})
    {
        if (format != "CLAP")
        {
            bool registered = false;
            for (const auto* provider : library.formats.getFormats()) registered |= provider->getName() == format;
            check(format + " final-target provider registration matches capability", registered == aura::pluginFormatEnabled(format));
        }
        if (aura::pluginFormatEnabled(format)) continue;
        juce::PluginDescription description;
        description.name = "Disabled provider recovery";
        description.pluginFormatName = format;
        description.fileOrIdentifier = format == "LV2" ? "urn:aura:disabled-provider" : "disabled-provider." + format.toLowerCase();
        description.numInputChannels = description.numOutputChannels = 2;
        auto slot = library.create(description, 48000, 256, format == "LV2" ? "retained-bundle.lv2" : "",
            format == "CLAP" ? "org.aura.disabled-provider" : format == "VST3" ? "00112233445566778899AABBCCDDEEFF" : "");
        check(format + " disabled provider returns explicit missing machine", !slot->processor && slot->error.contains("disabled"));
        const unsigned char opaque[] = {0, 255, 7, 128, 0, 42};
        slot->missingState.append(opaque, sizeof opaque);
        if (format == "LV2")
        {
            auto* overlay = new juce::DynamicObject;
            overlay->setProperty("ids", juce::var(juce::Array<juce::var>{"gain"}));
            auto* value = new juce::DynamicObject;
            value->setProperty("id", "gain"); value->setProperty("value", .37);
            overlay->setProperty("values", juce::var(juce::Array<juce::var>{juce::var(value)}));
            slot->hostParameters = juce::var(overlay);
        }
        aura::ProcessGraph original;
        original.lanes[0]->slots.push_back(std::move(slot));
        auto session = original.session();
        auto& insertRecord = session["lanes"].getArray()->getReference(0)["slots"].getArray()->getReference(0);
        insertRecord.getDynamicObject()->setProperty("futureRecoveryField", "retain exactly");
        const auto before = juce::JSON::toString(insertRecord);
        aura::ProcessGraph reopened;
        const auto loaded = reopened.loadSession(session, library);
        const auto saved = reopened.session();
        check(format + " disabled machine retains identity locator opaque overlay and unknown fields", loaded.isEmpty()
            && reopened.hasMissing() && before == juce::JSON::toString(saved["lanes"][0]["slots"][0]));
        check(format + " disabled machine prevents silently altered playback", loaded.isEmpty()
            && reopened.prepare(48000, 256).startsWith("Missing plugin:"));
        reopened.lanes[0]->slots[0]->bypass = true;
        check(format + " bypass cannot hide a disabled provider", reopened.prepare(48000, 256).startsWith("Missing plugin:"));
    }
    for (bool restoredLayout : {true, false})
    {
        aura::ProcessGraph graph; auto slot = std::make_unique<aura::Slot>();
        auto processor = std::make_unique<LayoutExpansion>(); auto* observed = processor.get();
        const bool configured = !restoredLayout || processor->expand();
        slot->processor = std::move(processor); graph.lanes[0]->slots.push_back(std::move(slot));
        const auto error = graph.prepare(48000, 256);
        check(restoredLayout ? "restored oversized layout is refused before plugin preparation"
                             : "prepare-time layout expansion is refused before processing",
            configured && error.contains(restoredLayout ? "after state restore" : "during preparation")
            && observed->prepares == (restoredLayout ? 0 : 1) && observed->blocks == 0);
    }
    Lifetime normal;
    int afterRelease = 0;
    {
        aura::ProcessGraph graph; graph.protection = false; insert(graph, normal);
        check("standalone graph prepares without a device owner", graph.prepare(48000, 256).isEmpty() && normal.active);
        juce::AudioBuffer<float> input(2, 8192), output(2, 8192);
        bool samples = true;
        for (int frames : {1, 7, 17, 32, 256, 8192})
        {
            for (int channel = 0; channel < 2; ++channel)
                std::fill_n(input.getWritePointer(channel), frames, 0.25f);
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, frames);
            for (int channel = 0; channel < 2; ++channel)
                for (int frame = 0; frame < frames; ++frame)
                    samples &= std::abs(output.getSample(channel, frame) - 0.125f) <= 2e-6f;
        }
        check("standalone graph processes variable blocks with original numeric tolerance", samples && normal.blocks == 6);
        auto session = graph.session();
        graph.running = true;
        juce::String error;
        check("one graph guard prevents preparation while owner is running", graph.prepare(96000, 256).isNotEmpty() && normal.rate == 48000);
        check("one graph guard prevents ordinary capture while owner is running", graph.session(&error).isVoid() && error.isNotEmpty());
        check("one graph guard prevents loading while owner is running", graph.loadSession(session, library).isNotEmpty());
        graph.running = false;
        check("standalone graph reprepares with selected rate", graph.prepare(96000, 256).isEmpty() && normal.rate == 96000);
        graph.stop(); afterRelease = normal.releases;
        check("quiescent graph stop releases resources and resets meters", !normal.active && !graph.running && graph.outputPeak == 0);
        output.clear(); output.addSample(0, 0, 1);
        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check("released standalone graph produces silence", output.getMagnitude(0, 256) == 0);
    }
    check("graph destruction does not duplicate completed owner release", normal.releases == afterRelease);

    Lifetime pending;
    int beforeDestroy = 0;
    {
        aura::ProcessGraph graph; insert(graph, pending);
        check("prepared standalone graph owns resource teardown", graph.prepare(44100, 17).isEmpty() && pending.active);
        beforeDestroy = pending.releases;
    }
    check("standalone graph destruction releases prepared resources once", !pending.active && pending.releases == beforeDestroy + 1);

    Lifetime first, second; second.fail = true;
    int firstReleased = 0, secondReleased = 0;
    {
        aura::ProcessGraph graph; insert(graph, first); insert(graph, second);
        const auto error = graph.prepare(48000, 256);
        check("partial preparation failure remains explicit", error.contains("partial preparation fixture"));
        check("partial preparation releases already active and failing plugin", !first.active && !second.active && first.prepares == 1 && second.prepares == 1);
        firstReleased = first.releases; secondReleased = second.releases;
    }
    check("failed preparation cleanup is not repeated during graph destruction", first.releases == firstReleased && second.releases == secondReleased);

    if (argc == 3) merge("hosted: ", aura::runHostedTests(juce::File(juce::String::fromUTF8(argv[2]))));
    auto* report = new juce::DynamicObject();
    report->setProperty("suite", "device-independent processing graph");
    report->setProperty("count", cases.size()); report->setProperty("failed", failed);
    report->setProperty("cases", juce::var(cases)); report->setProperty("deviceModuleLinked", false);
    juce::Array<juce::var> enabledProviders;
    for (const juce::String format : {"VST3", "LV2", "CLAP"})
        if (aura::pluginFormatEnabled(format)) enabledProviders.add(format);
    report->setProperty("enabledProviders", juce::var(enabledProviders));
    report->setProperty("colorQualification", colorQualification);
    report->setProperty("parametricQualification", parametricQualification);
    report->setProperty("matrixIrQualification", matrixIrQualification);
    report->setProperty("eqTextQualification", eqTextQualification);
    report->setProperty("graphicEqQualification", graphicEqQualification);
    report->setProperty("limiterQualification", limiterQualification);
    report->setProperty("truePeakQualification", truePeakQualification);
    report->setProperty("stereoFieldQualification",stereoFieldQualification);
    report->setProperty("stereoObservationQualification",stereoObservationQualification);
    report->setProperty("qShelfQualification", qShelfQualification);
    report->setProperty("bandLimitQualification", bandLimitQualification);
    report->setProperty("matrixIrGraphQualification", matrixIrGraphQualification);
    report->setProperty("historyQualification", historyQualification);
    report->setProperty("claimLimit", "Offline processing with JUCE plugin/GUI infrastructure; no device opened, ARM/mobile, hardware, whole-system, perceptual or realtime deadline claim.");
    const auto json = juce::JSON::toString(juce::var(report), true);
    std::cout << json << std::endl;
    return juce::File(juce::String::fromUTF8(argv[1])).replaceWithText(json) && failed == 0 ? 0 : 1;
}
