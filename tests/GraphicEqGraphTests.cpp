#include "audio/GraphicEqProcessor.h"
#include "audio/EqTextImport.h"
#include "audio/PluginLibrary.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <chrono>
#include <thread>
#include <functional>

namespace aura
{
namespace
{
void stoppedCurveOutcomeChecks(const std::function<void(const juce::String&, bool)>& check)
{
    auto effect=std::make_unique<GraphicEqProcessor>();std::string error;
    const GraphicEqCurve flat{{{20,0},{20000,0}},0},wanted{{{20,-6},{20000,-6}},0};
    const bool configured=effect->setCurve(flat,error);effect->prepareToPlay(48000,256);
    juce::AudioBuffer<float> block(2,256);juce::MidiBuffer midi;
    const auto process=[&]
    {
        for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)block.setSample(ch,n,.2f);
        effect->processBlock(block,midi);
    };
    const bool requested=configured && effect->isPrepared() && effect->requestLiveCurve(wanted,error);
    const float expected=float(.2*std::pow(10.,-6./20.));bool heard=false;
    const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while(requested && std::chrono::steady_clock::now()<until)
    {
        effect->serviceLiveEdits();process();
        // Inspect before the next message-owner service: the final fade sample
        // has reached audio, while authored/audible-generation still describe A.
        if(std::abs(block.getSample(0,255)-expected)<1e-8f && effect->audibleCurveGeneration()==0)
        {heard=true;break;}
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check("audio-completed curve reaches release before message-owner adoption",heard && effect->liveCurveEditPending() && effect->curve()==flat);
    effect->releaseResources();
    check("quiescent release adopts completed audio ACK without a false cancellation",heard && effect->curve()==wanted
        && !effect->unadoptedCurveCancelledOnRelease());
    effect->prepareToPlay(48000,256);
    const bool pending=effect->requestLiveCurve(flat,error);effect->releaseResources();
    check("release labels an unprocessed pending curve",pending && effect->unadoptedCurveCancelledOnRelease());
    const bool replaced=effect->setCurve(flat,error);
    check("explicit stopped curve replacement clears the previous cancellation",replaced && !effect->unadoptedCurveCancelledOnRelease());
}
void liveCurveChecks(const std::function<void(const juce::String&, bool)>& check)
{
    for (const auto rate : {48000, 176400, 192000, 352800, 384000})
    for (const auto phase : {GraphicEqProcessor::PhaseMode::minimumPhase, GraphicEqProcessor::PhaseMode::linearPhase,
                             GraphicEqProcessor::PhaseMode::shortLinearPhase})
    {
        auto processor = std::make_unique<GraphicEqProcessor>(phase);
        const GraphicEqCurve flat{{{20,0},{20000,0}},0};
        const std::string source = "# Original flat source\nGraphicEQ: 20 0; 20000 0\n";
        std::string error;
        bool configured = processor->setCurve(flat,error,source,"Live curve");
        processor->prepareToPlay(rate,256);
        const auto taps=processor->tapCount(); const auto latency=processor->getLatencySamples();
        const auto history=processor->preparedInputHistorySamples();
        check("live curve prepares fixed geometry",configured && processor->isPrepared() && processor->liveCurveEditingAvailable());
        std::atomic<std::uint64_t> changes{0}; processor->observeCurveChanges(&changes);
        juce::AudioBuffer<float> block(2,256); juce::MidiBuffer midi;
        const auto process=[&]
        {
            for(int c=0;c<2;++c) for(int n=0;n<256;++n) block.setSample(c,n,c==0?.1f:-.05f);
            processor->processBlock(block,midi);
        };
        const auto warmBlocks = int((history + 255) / 256 + 2);
        for(int n=0;n<warmBlocks;++n)process();
        auto wanted=flat;for(auto& point:wanted.points)point.gainDb=-6;
        const auto initialGeneration=changes.load();
        const bool requested=processor->requestLiveCurve(wanted,error);
        juce::MemoryBlock pendingState;processor->getStateInformation(pendingState);
        check("live curve requests invalidate matching and refuse an inaudible draft save",requested
            && changes.load()>initialGeneration && processor->liveCurveEditPending()
            && pendingState.getSize()==0 && !processor->stateSaveSucceeded() && processor->curve()==flat);
        const auto settle=[&]
        {
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
            while(processor->liveCurveEditPending() && std::chrono::steady_clock::now()<deadline)
            {process();processor->serviceLiveEdits();std::this_thread::sleep_for(std::chrono::milliseconds(1));}
            return !processor->liveCurveEditPending();
        };
        check("background live design reaches audible completion without a new prepare",settle()
            && processor->curve()==wanted && processor->audibleCurveGeneration()==1 && processor->liveCurveError().empty()
            && processor->tapCount()==taps && processor->getLatencySamples()==latency
            && processor->preparedInputHistorySamples()==history && processor->originalLiveSourceText()==source);
        for(int n=0;n<70;++n)process();
        const auto gain=std::pow(10.0,-6.0/20.0);
        bool pcm=true;for(int n=0;n<256;++n)pcm &= std::abs(double(block.getSample(0,n))-.1*gain)<1e-6
            && std::abs(double(block.getSample(1,n))+.05*gain)<1e-6;
        check("completed live edit changes real stereo PCM at unchanged latency",pcm);
        juce::MemoryBlock state;processor->getStateInformation(state);
        auto reopened=std::make_unique<GraphicEqProcessor>();reopened->setStateInformation(state.getData(),int(state.getSize()));
        reopened->prepareToPlay(rate,256);
        check("live state reopens exact audible FIR and fixed budget",processor->stateSaveSucceeded()
            && state.getSize()>40 && std::memcmp(state.getData(),"GQE4",4)==0 && reopened->isPrepared()
            && reopened->phaseMode()==phase && reopened->curve()==wanted && reopened->sourceText()==processor->sourceText()
            && reopened->preparedImpulse()==processor->preparedImpulse() && reopened->getLatencySamples()==latency);
        auto malformed=state;
        if(malformed.getSize()>40) static_cast<std::uint8_t*>(malformed.getData())[36]=3;
        reopened->setStateInformation(malformed.getData(),int(malformed.getSize()));
        check("malformed live design budget refuses instead of changing the saved geometry",!reopened->isConfigured()
            && !reopened->isPrepared() && !reopened->stateWasAccepted());
        const auto before=processor->preparedImpulse();
        const GraphicEqCurve impossible{{{20,0},{999,0},{1000,-60},{1001,0},{20000,0}},0};
        const bool sharpRequested=processor->requestLiveCurve(impossible,error);
        check("unrepresentable live curve keeps the audible FIR and generation",sharpRequested && settle()
            && !processor->liveCurveError().empty() && processor->curve()==wanted
            && processor->preparedImpulse()==before && processor->audibleCurveGeneration()==1
            && processor->getLatencySamples()==latency);
        bool queued=true;
        for(const double db:{-3.,-9.,-12.})
        {for(auto& point:wanted.points)point.gainDb=db;queued &= processor->requestLiveCurve(wanted,error);}
        check("coalesced live requests eventually adopt the latest authored curve",queued && settle()
            && processor->curve()==wanted && processor->audibleCurveGeneration()==5 && processor->liveCurveError().empty());
        processor->observeCurveChanges(nullptr);
        processor->requestLiveCurve(flat,error);processor->releaseResources();
        check("release cancels owned design and transition without saving an unadopted curve",!processor->isPrepared()
            && !processor->liveCurveEditPending() && processor->curve()==wanted);
    }
    {
        PluginLibrary library;juce::String error;
        const std::string original="# Retain import provenance\nGraphicEQ: 20 0; 20000 0\n";
        auto document=makeEqTextSession(original,"Live provenance",error);
        auto graph=std::make_unique<ProcessGraph>();
        const bool loaded=document.isObject() && graph->loadSession(document,library).isEmpty() && graph->prepare(48000,256).isEmpty();
        auto* effect=loaded?dynamic_cast<GraphicEqProcessor*>(graph->lanes[0]->slots[0]->processor.get()):nullptr;
        if(effect)
        {
            graph->lanes[0]->slots[0]->sessionRecord.getDynamicObject()->setProperty("retainedExtension","keep");
            const auto id=graph->lanes[0]->slots[0]->instanceId;
            const auto generation=graph->controlChangeGeneration();std::string problem;
            const GraphicEqCurve wanted{{{20,-3},{20000,-3}},0};
            const bool requested=effect->requestLiveCurve(wanted,problem);
            check("prepared graph observes nonparameter curve edits through the slot lifetime",requested && graph->controlChangeGeneration()>generation);
            juce::AudioBuffer<float> input(2,256),output(2,256);input.clear();
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
            while(effect->liveCurveEditPending() && std::chrono::steady_clock::now()<deadline)
            {
                graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
                effect->serviceLiveEdits();std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            graph->stop();const auto saved=graph->session(&error);const auto insert=saved["lanes"][0]["slots"][0];
            check("live graph save retains original text, node identity and unrelated record fields",!effect->liveCurveEditPending()
                && saved.isObject() && error.isEmpty() && insert["instanceId"].toString()==id
                && insert["retainedExtension"].toString()=="keep" && insert["curveEdit"]["originalSourceText"].toString().toStdString()==original
                && insert["curveEdit"]["pointCount"]==juce::var(2) && effect->curve()==wanted);
        }
        else check("prepared graph live provenance fixture is valid",false);
    }
}
}
juce::var runGraphicEqGraphTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject; item->setProperty("name", name); item->setProperty("passed", passed);
        cases.add(juce::var(item)); failed += !passed;
    };
    stoppedCurveOutcomeChecks(check);
    PluginLibrary library;
    const auto* descriptor = PluginLibrary::findBuiltin("graphic-eq");
    check("curve provider requires an authored asset and version", descriptor && descriptor->requiresAsset
        && descriptor->version == 1 && !PluginLibrary::findBuiltin("graphic-eq", 2));
    ProcessGraph missing; missing.lanes[0]->slots.push_back(library.builtin("graphic-eq"));
    juce::String error;
    check("unconfigured curve cannot prepare as a neutral correction", missing.prepare(48000, 256).contains("Curve EQ"));
    check("unconfigured curve cannot save a misleading session", missing.session(&error).isVoid() && error.contains("Curve EQ"));
    const std::string text = "# Synthetic correction, not a measured headphone\nGraphicEQ: 20 -6; 200 -3; 2000 -8; 20000 -6\n";
    auto document = makeEqTextSession(text, "Synthetic curve", error);
    check("common no-preamp GraphicEQ imports as one actual curve processor", document.isObject() && error.isEmpty()
        && document["lanes"][0]["slots"].size() == 1 && document["lanes"][0]["slots"][0]["builtin"].toString() == "graphic-eq"
        && document["eqTextImport"]["sourceText"].toString().toStdString() == text
        && document["eqTextImport"]["pointCount"] == juce::var(4));
    ProcessGraph restored;
    const bool loaded = document.isObject() && restored.loadSession(document, library).isEmpty();
    check("curve import retains ordinary new-session protection", loaded && restored.protection);
    if (loaded)
    {
        auto* curve = dynamic_cast<GraphicEqProcessor*>(restored.lanes[0]->slots[0]->processor.get());
        check("restored processor retains original source and file gain", curve && curve->sourceText() == text
            && curve->curve().preampDb == 0 && curve->wetMixPercent() == 100 && curve->outputTrimDb() == 0);
        restored.protection = false; // Isolate finite FIR history from the separate recursive guard envelope.
        check("prepared curve exposes finite history and declared computational latency", restored.prepare(48000, 256).isEmpty()
            && curve && curve->isPrepared() && curve->tapCount() == 16384 && curve->getLatencySamples() == 256
            && restored.preparedInputHistory().kind == PreparedInputHistory::Kind::finite
            && restored.preparedInputHistory().warmupCoverageSamples >= curve->preparedInputHistorySamples());
        restored.stop();
        check("ordinary curve session accepts nonzero output trim", curve && curve->setParameterPlain("trim", -7.25f));
        auto captured = restored.session(&error);
        ProcessGraph reopened;
        const bool roundtrip = captured.isObject() && error.isEmpty() && reopened.loadSession(captured, library).isEmpty();
        auto* copy = roundtrip ? dynamic_cast<GraphicEqProcessor*>(reopened.lanes[0]->slots[0]->processor.get()) : nullptr;
        check("ordinary saved curve session reopens nonzero trim, exact doubles and original text", copy && curve && copy->curve() == curve->curve()
            && copy->sourceText() == text && copy->title() == "Synthetic curve" && copy->outputTrimDb() == -7.25f);
    }
    for (const auto* bad : {"GraphicEQ: 20 -3; 20000 -2\nChannel: L\n",
                           "GraphicEQ: 20 -3; 20000 -2\nFilter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1\n",
                           "GraphicEQ: 20 -3; 20 -2\n", "GraphicEQ: 20 nan; 20000 -2\n"})
        check("unsupported or malformed GraphicEQ never produces a partial graph", !makeEqTextSession(bad, "Rejected", error).isObject() && error.isNotEmpty());

    // This independent impulse oracle checks the real graph/provider path,
    // partition latency, bypass compensation and channel isolation. Constant
    // attenuation has a known analytic response at every sample rate.
    const std::string constant = "Preamp: -6 dB\nGraphicEQ: 20 -6; 20000 -6\n";
    const auto simple = makeEqTextSession(constant, "Constant", error);
    double worst = 0;
    for (const auto rate : {44100, 48000, 96000, 384000}) for (const bool bypass : {false, true})
    {
        ProcessGraph graph;
        bool good = simple.isObject() && graph.loadSession(simple, library).isEmpty();
        graph.protection = false;
        if (good) graph.lanes[0]->slots[0]->bypass = bypass;
        good = good && graph.prepare(rate, 256).isEmpty() && graph.pdcLatency == 256;
        std::array<std::vector<float>, 2> output;
        for (auto& side : output) side.resize(1536);
        if (good)
        {
            size_t position = 0; const size_t blocks[] = {1, 31, 127, 256}; size_t step = 0;
            while (position < output[0].size())
            {
                const size_t count = std::min(blocks[step++ % 4], output[0].size() - position);
                std::array<float, 256> left{}, right{};
                if (position == 0) left[0] = .125f;
                if (position <= 17 && position + count > 17) right[17 - position] = -.0625f;
                const float* in[] = {left.data(), right.data()};
                float* out[] = {output[0].data() + position, output[1].data() + position};
                graph.process(in, 2, out, 2, int(count)); position += count;
            }
            const double gain = bypass ? 1 : std::pow(10.0, -12.0 / 20);
            for (size_t i = 0; i < output[0].size(); ++i)
            {
                const double expected = i == 256 ? .125 * gain : 0;
                const double delta = std::abs(double(output[0][i]) - expected);
                const double expectedRight = i == 273 ? -.0625 * gain : 0;
                const double rightDelta = std::abs(double(output[1][i]) - expectedRight);
                worst = std::max(worst, delta);
                worst = std::max(worst, rightDelta);
                good = good && std::isfinite(output[0][i]) && std::isfinite(output[1][i]) && delta < 2e-6 && rightDelta < 2e-6;
            }
        }
        check("analytic constant response, PDC/bypass and no cross-channel feed " + juce::String(rate) + (bypass ? " bypass" : " wet"), good);
    }
    for (const auto rate : {44100, 48000, 96000, 384000}) for (const bool bypass : {false, true})
    {
        ProcessGraph graph;
        bool good = simple.isObject() && graph.loadSession(simple, library).isEmpty();
        auto* processor = good ? dynamic_cast<GraphicEqProcessor*>(graph.lanes[0]->slots[0]->processor.get()) : nullptr;
        std::string problem;
        good &= processor && processor->setPhaseMode(GraphicEqProcessor::PhaseMode::linearPhase, problem);
        graph.protection = false;
        if (good) graph.lanes[0]->slots[0]->bypass = bypass;
        good = good && graph.prepare(rate, 256).isEmpty() && processor && processor->isPrepared();
        const auto expectedLatency = int(MatrixConvolver::latencySamples + (GraphicEqDesign::tapCount(rate) - 2) / 2);
        good &= graph.pdcLatency == expectedLatency && processor && processor->getLatencySamples() == expectedLatency
            && processor->firGroupDelaySamples() == std::size_t(expectedLatency) - MatrixConvolver::latencySamples
            && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::finite
            && graph.preparedInputHistory().warmupCoverageSamples >= processor->preparedInputHistorySamples();
        std::array<std::vector<float>, 2> output;
        for (auto& side : output) side.resize(std::size_t(expectedLatency) + 512);
        if (good)
        {
            std::size_t position = 0, step = 0;
            constexpr std::array<std::size_t, 4> blocks{1, 31, 127, 256};
            while (position < output[0].size())
            {
                const auto count = std::min(blocks[step++ % blocks.size()], output[0].size() - position);
                std::array<float, 256> left{}, right{};
                if (position == 0) left[0] = .125f;
                if (position <= 17 && position + count > 17) right[17 - position] = -.0625f;
                const float* in[] = {left.data(), right.data()};
                float* out[] = {output[0].data() + position, output[1].data() + position};
                graph.process(in, 2, out, 2, int(count)); position += count;
            }
            const double gain = bypass ? 1 : std::pow(10.0, -12.0 / 20);
            for (std::size_t i = 0; i < output[0].size(); ++i)
                good &= std::abs(double(output[0][i]) - (i == std::size_t(expectedLatency) ? .125 * gain : 0)) < 2e-6
                    && std::abs(double(output[1][i]) - (i == std::size_t(expectedLatency) + 17 ? -.0625 * gain : 0)) < 2e-6;
        }
        check("linear phase analytic delayed identity, total PDC/bypass and stereo isolation " + juce::String(rate)
            + (bypass ? " bypass" : " wet"), good);
    }
    GraphicEqCurve flat{{{20, -12}, {20000, -12}}, 0};
    for (const float mix : {0.f, 37.5f, 100.f}) for (const float trimDb : {0.f, -6.f, 6.f})
    {
        auto processorOwner = std::make_unique<GraphicEqProcessor>(GraphicEqProcessor::PhaseMode::linearPhase);
        auto& processor = *processorOwner; std::string problem;
        bool good = processor.setCurve(flat, problem) && processor.setParameterPlain("mix", mix)
            && processor.setParameterPlain("trim", trimDb);
        processor.prepareToPlay(48000, 256);
        const auto delay = 256 + 8191;
        good &= processor.isPrepared() && processor.getLatencySamples() == delay && processor.firGroupDelaySamples() == 8191
            && processor.tapCount() == 16383 && processor.requiredHistorySamples() == 256 + 16383 - 1
            && std::abs(processor.getTailLengthSeconds() - double(256 + 16383 - 1) / 48000) < 1e-12
            && processor.preparedInputHistorySamples() >= processor.requiredHistorySamples();
        // More than two delay-ring lengths, and more than one internal scratch
        // chunk, catches dry-ring wrap and stale dry data in partial mixes.
        juce::AudioBuffer<float> buffer(2, delay * 3 + 512); buffer.clear();
        buffer.setSample(0, 0, .125f); buffer.setSample(1, delay + 17, -.0625f);
        juce::MidiBuffer midi; processor.processBlock(buffer, midi);
        const double gain = ((1 - mix / 100.0) + (mix / 100.0) * std::pow(10.0, -.6)) * std::pow(10.0, trimDb / 20.0);
        for (int i = 0; i < buffer.getNumSamples(); ++i)
            good &= std::abs(double(buffer.getSample(0, i)) - (i == delay ? .125 * gain : 0)) < 2e-6
                && std::abs(double(buffer.getSample(1, i)) - (i == delay * 2 + 17 ? -.0625 * gain : 0)) < 2e-6;
        processor.reset(); buffer.clear(); processor.processBlock(buffer, midi);
        good &= buffer.getMagnitude(0, buffer.getNumSamples()) == 0;
        check("linear phase dry/wet/trim align to total delay through ring wraps and reset, mix " + juce::String(mix)
            + " trim " + juce::String(trimDb), good);
    }
    for (const float mix : {0.f, 37.5f, 100.f}) for (const float trimDb : {0.f, -6.f, 6.f})
    {
        auto heapProcessor = std::make_unique<GraphicEqProcessor>(); auto& processor = *heapProcessor; std::string problem;
        bool good = processor.setCurve(flat, problem) && processor.setParameterPlain("mix", mix)
            && processor.setParameterPlain("trim", trimDb) && processor.outputTrimDb() == trimDb;
        processor.prepareToPlay(48000, 256); good &= processor.isPrepared() && processor.getLatencySamples() == 256;
        juce::AudioBuffer<float> buffer(2, 1536); buffer.clear(); buffer.setSample(0, 0, .125f); buffer.setSample(1, 17, -.0625f);
        juce::MidiBuffer midi; processor.processBlock(buffer, midi);
        const double gain = ((1 - mix / 100.0) + (mix / 100.0) * std::pow(10.0, -.6)) * std::pow(10.0, trimDb / 20.0);
        for (int i = 0; i < buffer.getNumSamples(); ++i)
            good &= std::abs(buffer.getSample(0, i) - (i == 256 ? .125 * gain : 0)) < 2e-6
                && std::abs(buffer.getSample(1, i) - (i == 273 ? -.0625 * gain : 0)) < 2e-6;
        check("post-mix trim applies analytic stereo gain with unchanged delay, mix " + juce::String(mix)
            + " trim " + juce::String(trimDb), good);
        if (trimDb == 0)
        {
            // Reproduce the previous provider's convolution + aligned MIX
            // operations without a TRIM stage, using nontrivial stereo PCM.
            auto heapLegacy = std::make_unique<MatrixConvolver>(); auto& legacy = *heapLegacy; MatrixConvolver::Matrix matrix;
            matrix[0] = matrix[3] = processor.preparedImpulse();
            matrix[1].assign(matrix[0].size(), 0.f); matrix[2].assign(matrix[0].size(), 0.f);
            bool exact = processor.outputTrimDb() == 0 && legacy.prepare(matrix);
            juce::AudioBuffer<float> input(2, 2049), expected(2, 2049);
            for (int c = 0; c < 2; ++c) for (int i = 0; i < input.getNumSamples(); ++i)
                input.setSample(c, i, float(((i * (c ? 47 : 31) + c * 13) % 257) - 128) / 1024.f);
            legacy.process(input.getReadPointer(0), input.getReadPointer(1),
                expected.getWritePointer(0), expected.getWritePointer(1), std::size_t(input.getNumSamples()));
            const float wet = mix / 100.f;
            if (wet != 1.f) for (int c = 0; c < 2; ++c) for (int i = 0; i < input.getNumSamples(); ++i)
            {
                const float dry = i >= 256 ? input.getSample(c, i - 256) : 0.f;
                expected.setSample(c, i, wet == 0.f ? dry
                    : float(double(wet) * expected.getSample(c, i) + (1.0 - double(wet)) * dry));
            }
            processor.reset(); processor.processBlock(input, midi);
            for (int c = 0; c < 2; ++c)
                exact &= std::memcmp(input.getReadPointer(c), expected.getReadPointer(c), std::size_t(input.getNumSamples()) * sizeof(float)) == 0;
            check("default zero trim preserves previous MIX PCM bit for bit " + juce::String(mix), exact);
        }
    }
    {
        auto heapProcessor = std::make_unique<GraphicEqProcessor>(); auto& processor = *heapProcessor; std::string problem;
        bool good = processor.setCurve(flat, problem) && processor.setParameterPlain("mix", 37.5f);
        processor.prepareToPlay(48000, 256); good &= processor.isPrepared();
        const auto kernel = processor.preparedImpulse();
        const auto taps = processor.tapCount(), history = processor.requiredHistorySamples();
        const auto inputHistory = processor.preparedInputHistorySamples();
        juce::AudioBuffer<float> buffer(2, 1536); juce::MidiBuffer midi;
        const auto fill = [&]
        { for (int i = 0; i < buffer.getNumSamples(); ++i) { buffer.setSample(0, i, .125f); buffer.setSample(1, i, -.0625f); } };
        fill(); processor.processBlock(buffer, midi);
        juce::RangedAudioParameter* trimParameter = nullptr;
        for (auto* p : processor.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged && ranged->getParameterID() == "trim") trimParameter = ranged;
        good &= trimParameter && trimParameter->getName(128) == "Output trim (dB)" && trimParameter->getDefaultValue() == trimParameter->convertTo0to1(0);
        if (trimParameter)
        {
            trimParameter->beginChangeGesture();
            trimParameter->setValueNotifyingHost(trimParameter->convertTo0to1(-6));
        }
        buffer.setSize(2, 1200); fill(); processor.processBlock(buffer, midi);
        const double target = std::pow(10.0, -6.0 / 20.0);
        const double mixed = .625 + .375 * std::pow(10.0, -.6);
        for (const int i : {0, 479, 958, 959, 960, 1199})
        {
            const double gain = 1 + (target - 1) * std::min(1.0, (i + 1) / 960.0);
            good &= std::abs(buffer.getSample(0, i) - .125 * mixed * gain) < 2e-6
                && std::abs(buffer.getSample(1, i) + .0625 * mixed * gain) < 2e-6;
        }
        good &= buffer.getSample(0, 0) < .125 * mixed && buffer.getSample(0, 0) > .125 * mixed * target
            && std::abs(buffer.getSample(0, 959) - buffer.getSample(0, 1199)) < 2e-7
            && processor.getLatencySamples() == 256 && processor.preparedSampleRate() == 48000
            && processor.tapCount() == taps && processor.requiredHistorySamples() == history
            && processor.preparedInputHistorySamples() == inputHistory && processor.preparedImpulse() == kernel;
        check("live TRIM changes stereo PCM before gesture end, reaches target in 20ms and retains FIR/PDC/history", good);
        if (trimParameter) trimParameter->endChangeGesture();
        good = processor.setParameterPlain("trim", -12);
        processor.reset(); buffer.setSize(2, 512); buffer.clear(); buffer.setSample(0, 0, .125f); buffer.setSample(1, 17, -.0625f);
        processor.processBlock(buffer, midi);
        const double resetGain = mixed * std::pow(10.0, -.6);
        good &= std::abs(buffer.getSample(0, 256) - .125 * resetGain) < 2e-6
            && std::abs(buffer.getSample(1, 273) + .0625 * resetGain) < 2e-6;
        check("reset immediately adopts current output trim without a startup ramp", good);
    }
    {
        auto heapProcessor = std::make_unique<GraphicEqProcessor>(); auto& processor = *heapProcessor; std::string problem;
        const std::string source = "GraphicEQ: 20 -12; 20000 -12\n";
        bool good = processor.setCurve(flat, problem, source, "Trim state") && processor.setParameterPlain("mix", 37.5f)
            && processor.outputTrimDb() == 0;
        juce::MemoryBlock legacy; processor.getStateInformation(legacy);
        good &= processor.stateSaveSucceeded() && legacy.getSize() == 28 + 32 + source.size() + std::strlen("Trim state")
            && std::memcmp(legacy.getData(), "GQE1", 4) == 0;
        good &= processor.setParameterPlain("trim", 12);
        processor.setStateInformation(legacy.getData(), int(legacy.getSize()));
        good &= processor.stateWasAccepted() && processor.outputTrimDb() == 0 && processor.wetMixPercent() == 37.5f
            && processor.curve() == flat && processor.sourceText() == source && processor.title() == "Trim state";
        juce::MemoryBlock legacyAgain; processor.getStateInformation(legacyAgain);
        good &= processor.stateSaveSucceeded() && legacyAgain == legacy;
        check("legacy GQE1 restores zero trim and retains exact source/state bytes", good);

        good = processor.setParameterPlain("trim", -24) && processor.outputTrimDb() == -24
            && processor.setParameterPlain("trim", 12) && processor.outputTrimDb() == 12
            && processor.setParameterPlain("trim", -6.5f);
        for (const float bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -24.01f, 12.01f})
            good &= !processor.setParameterPlain("trim", bad) && processor.outputTrimDb() == -6.5f;
        good &= !processor.setParameterPlain("unknown", 0) && processor.wetMixPercent() == 37.5f;
        check("TRIM setter accepts both bounds and rejects nonfinite/out-of-range values without a change", good);
        juce::MemoryBlock state; processor.getStateInformation(state);
        good = processor.stateSaveSucceeded() && state.getSize() == legacy.getSize() + 4
            && std::memcmp(state.getData(), "GQE2", 4) == 0;
        auto heapReopened = std::make_unique<GraphicEqProcessor>(); auto& reopened = *heapReopened; reopened.setStateInformation(state.getData(), int(state.getSize()));
        good &= reopened.stateWasAccepted() && reopened.outputTrimDb() == -6.5f && reopened.wetMixPercent() == 37.5f
            && reopened.curve() == flat && reopened.sourceText() == source && reopened.title() == "Trim state";
        juce::MemoryBlock again; reopened.getStateInformation(again); good &= reopened.stateSaveSucceeded() && again == state;
        check("nonzero TRIM GQE2 roundtrip retains parameter, curve and original source", good);

        const auto rejects = [&](const juce::MemoryBlock& bad)
        {
            reopened.setStateInformation(state.getData(), int(state.getSize()));
            const bool seeded = reopened.stateWasAccepted();
            reopened.setStateInformation(bad.getData(), int(bad.getSize()));
            juce::AudioBuffer<float> buffer(2, 32); buffer.clear(); buffer.setSample(0, 0, .125f);
            juce::MidiBuffer midi; reopened.processBlock(buffer, midi);
            juce::MemoryBlock saved; reopened.getStateInformation(saved);
            return seeded && !reopened.stateWasAccepted() && !reopened.isConfigured() && !reopened.isPrepared()
                && reopened.preparedImpulse().empty() && reopened.curve().points.empty()
                && reopened.sourceText().empty() && reopened.title().empty() && reopened.outputTrimDb() == 0
                && buffer.getMagnitude(0, buffer.getNumSamples()) == 0 && !reopened.stateSaveSucceeded() && saved.getSize() == 0;
        };
        bool rejected = true;
        for (const float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -24.01f, 12.01f})
        {
            auto bad = state; const auto bits = std::bit_cast<std::uint32_t>(value);
            if (bad.getSize() < 32) { rejected = false; continue; }
            for (unsigned i = 0; i < 4; ++i) static_cast<std::uint8_t*>(bad.getData())[28 + i] = static_cast<std::uint8_t>(bits >> (i * 8));
            rejected &= rejects(bad);
        }
        auto truncated = state; truncated.setSize(31); rejected &= rejects(truncated);
        auto shortPayload = state; if (shortPayload.getSize()) shortPayload.setSize(shortPayload.getSize() - 1); rejected &= rejects(shortPayload);
        auto trailing = state; const char extra = 0; trailing.append(&extra, 1); rejected &= rejects(trailing);
        auto wrongVersion = state; if (wrongVersion.getSize() >= 4) static_cast<char*>(wrongVersion.getData())[3] = '1'; rejected &= rejects(wrongVersion);
        check("malformed/nonfinite/range/truncated GQE2 cannot accept stale configured audio or state", rejected);
        reopened.setStateInformation(state.getData(), int(state.getSize()));
        reopened.prepareToPlay(48000, 256);
        const bool wasPrepared = reopened.isPrepared();
        reopened.setStateInformation(truncated.getData(), int(truncated.getSize()));
        check("rejected TRIM state also discards a previously prepared kernel", wasPrepared && !reopened.isPrepared()
            && !reopened.isConfigured() && !reopened.stateWasAccepted() && reopened.preparedImpulse().empty());
    }
    {
        auto heapProcessor = std::make_unique<GraphicEqProcessor>(); auto& processor = *heapProcessor; std::string problem;
        bool good = processor.setCurve(flat, problem); processor.prepareToPlay(48000, 256);
        juce::AudioBuffer<float> buffer(2, 1536); juce::MidiBuffer midi;
        for (int c = 0; c < 2; ++c) for (int i = 0; i < buffer.getNumSamples(); ++i) buffer.setSample(c, i, .125f);
        processor.processBlock(buffer, midi);
        good &= processor.setParameterPlain("mix", 0);
        buffer.setSize(2, 1200);
        for (int c = 0; c < 2; ++c) for (int i = 0; i < buffer.getNumSamples(); ++i) buffer.setSample(c, i, .125f);
        processor.processBlock(buffer, midi);
        for (const int i : {0, 479, 959, 1199})
        {
            const double wet = std::max(0.0, 1 - (i + 1) / 960.0);
            const double expected = .125 * (1 - wet + wet * std::pow(10.0, -.6));
            good &= std::abs(buffer.getSample(0, i) - expected) < 2e-6 && std::abs(buffer.getSample(1, i) - expected) < 2e-6;
        }
        check("live mix change reaches the new value through a 20ms ramp", good);
        const auto prior = processor.curve();
        check("inconsistent retained source cannot replace an authored curve", !processor.setCurve(flat, problem, "GraphicEQ: 20 -3; 20000 -3")
            && processor.curve() == prior && processor.isPrepared());
        processor.prepareToPlay(32000, 256); buffer.clear(); buffer.setSample(0, 0, .1f); processor.processBlock(buffer, midi);
        check("unsupported reprepare cannot keep rendering an older kernel", !processor.isPrepared()
            && processor.preparedImpulse().empty() && buffer.getMagnitude(0, buffer.getNumSamples()) == 0);
        processor.setCurve(flat, problem); juce::MemoryBlock state; processor.getStateInformation(state);
        check("configured state can be captured", processor.stateSaveSucceeded() && state.getSize() > 0);
        if (state.getSize())
        {
            static_cast<char*>(state.getData())[0] = 'X'; processor.setStateInformation(state.getData(), int(state.getSize()));
            check("unknown state version cannot become a neutral or old correction", !processor.stateWasAccepted() && !processor.isConfigured() && !processor.isPrepared());
        }
    }
    {
        auto heapProcessor = std::make_unique<GraphicEqProcessor>(); auto& processor = *heapProcessor; std::string problem;
        const GraphicEqCurve unrepresentable{{{20, 0}, {999, 0}, {1000, -60}, {1001, 0}, {20000, 0}}, 0};
        bool good = processor.setCurve(flat, problem);
        processor.prepareToPlay(48000, 256); good &= processor.isPrepared();
        good &= processor.setCurve(unrepresentable, problem);
        processor.prepareToPlay(48000, 256);
        juce::AudioBuffer<float> buffer(2, 512); buffer.clear(); buffer.setSample(0, 0, .125f);
        juce::MidiBuffer midi; processor.processBlock(buffer, midi);
        juce::MemoryBlock saved; processor.getStateInformation(saved);
        good &= !processor.isPrepared() && processor.preparedImpulse().empty()
            && buffer.getMagnitude(0, buffer.getNumSamples()) == 0
            && processor.curve() == unrepresentable && processor.stateSaveSucceeded() && saved.getSize() > 0;
        auto heapReopened = std::make_unique<GraphicEqProcessor>(); auto& reopened = *heapReopened; reopened.setStateInformation(saved.getData(), int(saved.getSize()));
        good &= reopened.stateWasAccepted() && reopened.curve() == unrepresentable;
        check("unrepresentable sharp correction cannot render old or neutral audio but remains saveable", good);
    }
    {
        using PhaseMode = GraphicEqProcessor::PhaseMode;
        const std::string source = "# Preserve phase outside source syntax\nGraphicEQ: 20 -12; 20000 -12\n";
        auto processorOwner = std::make_unique<GraphicEqProcessor>();
        auto& processor = *processorOwner; std::string problem;
        bool good = processor.phaseMode() == PhaseMode::minimumPhase && processor.setCurve(flat, problem, source, "Phase state")
            && processor.setParameterPlain("mix", 37.5f);
        juce::MemoryBlock legacy; processor.getStateInformation(legacy);
        good &= processor.stateSaveSucceeded() && std::memcmp(legacy.getData(), "GQE1", 4) == 0
            && processor.setPhaseMode(PhaseMode::linearPhase, problem);
        juce::MemoryBlock linearUnityTrim; processor.getStateInformation(linearUnityTrim);
        good &= processor.stateSaveSucceeded() && linearUnityTrim.getSize() == legacy.getSize() + 8
            && std::memcmp(linearUnityTrim.getData(), "GQE3", 4) == 0 && processor.setParameterPlain("trim", -6.5f);
        juce::MemoryBlock state; processor.getStateInformation(state);
        good &= processor.stateSaveSucceeded() && state.getSize() == linearUnityTrim.getSize();
        auto reopenedOwner = std::make_unique<GraphicEqProcessor>();
        auto& reopened = *reopenedOwner;
        reopened.setStateInformation(state.getData(), int(state.getSize()));
        good &= reopened.stateWasAccepted() && reopened.phaseMode() == PhaseMode::linearPhase
            && reopened.curve() == flat && reopened.sourceText() == source && reopened.title() == "Phase state"
            && reopened.wetMixPercent() == 37.5f && reopened.outputTrimDb() == -6.5f;
        juce::MemoryBlock again; reopened.getStateInformation(again);
        good &= reopened.stateSaveSucceeded() && state == again;
        reopened.setStateInformation(linearUnityTrim.getData(), int(linearUnityTrim.getSize()));
        good &= reopened.stateWasAccepted() && reopened.phaseMode() == PhaseMode::linearPhase && reopened.outputTrimDb() == 0;
        check("GQE3 persists linear phase independently of unchanged source, mix and optional zero/nonzero trim", good);

        reopened.prepareToPlay(48000, 256);
        const auto kernel = reopened.preparedImpulse();
        const auto oldLatency = reopened.getLatencySamples();
        const bool wasPrepared = reopened.isPrepared();
        good = !reopened.setPhaseMode(PhaseMode::minimumPhase, problem) && !problem.empty()
            && reopened.phaseMode() == PhaseMode::linearPhase && reopened.isPrepared()
            && reopened.getLatencySamples() == oldLatency && reopened.preparedImpulse() == kernel;
        good &= !reopened.setPhaseMode(static_cast<PhaseMode>(3), problem) && !problem.empty()
            && reopened.phaseMode() == PhaseMode::linearPhase && reopened.isPrepared() && reopened.preparedImpulse() == kernel;
        reopened.releaseResources();
        good &= reopened.firGroupDelaySamples() == 0 && reopened.getLatencySamples() == 0
            && reopened.setPhaseMode(PhaseMode::minimumPhase, problem) && reopened.phaseMode() == PhaseMode::minimumPhase;
        reopened.getStateInformation(again);
        good &= reopened.stateSaveSucceeded() && again == legacy;
        check("phase changes refuse while prepared or invalid, and stopped minimum phase restores exact legacy bytes", wasPrepared && good);

        const auto rejects = [&](const juce::MemoryBlock& bad)
        {
            reopened.setStateInformation(state.getData(), int(state.getSize()));
            const bool seeded = reopened.stateWasAccepted();
            reopened.prepareToPlay(48000, 256);
            const bool prepared = reopened.isPrepared();
            reopened.setStateInformation(bad.getData(), int(bad.getSize()));
            juce::AudioBuffer<float> buffer(2, 32); buffer.clear(); buffer.setSample(0, 0, .125f);
            juce::MidiBuffer midi; reopened.processBlock(buffer, midi);
            juce::MemoryBlock saved; reopened.getStateInformation(saved);
            return seeded && prepared && !reopened.stateWasAccepted() && !reopened.isConfigured() && !reopened.isPrepared()
                && reopened.preparedImpulse().empty() && reopened.curve().points.empty() && reopened.sourceText().empty()
                && reopened.title().empty() && reopened.phaseMode() == PhaseMode::minimumPhase && reopened.firGroupDelaySamples() == 0
                && reopened.getLatencySamples() == 0 && reopened.outputTrimDb() == 0 && reopened.wetMixPercent() == 100
                && buffer.getMagnitude(0, buffer.getNumSamples()) == 0 && !reopened.stateSaveSucceeded() && saved.getSize() == 0;
        };
        bool rejected = true;
        for (const std::uint32_t invalidMode : {std::uint32_t{3}, std::numeric_limits<std::uint32_t>::max()})
        {
            auto bad = state;
            if (bad.getSize() < 36) { rejected = false; continue; }
            for (unsigned i = 0; i < 4; ++i) static_cast<std::uint8_t*>(bad.getData())[32 + i] = static_cast<std::uint8_t>(invalidMode >> (i * 8));
            rejected &= rejects(bad);
        }
        auto truncated = state; truncated.setSize(35); rejected &= rejects(truncated);
        auto shortPayload = state; if (shortPayload.getSize()) shortPayload.setSize(shortPayload.getSize() - 1); rejected &= rejects(shortPayload);
        auto trailing = state; const char extra = 0; trailing.append(&extra, 1); rejected &= rejects(trailing);
        auto wrongVersion = state; if (wrongVersion.getSize() >= 4) static_cast<char*>(wrongVersion.getData())[3] = '2'; rejected &= rejects(wrongVersion);
        check("invalid mode and malformed GQE3 reject the complete state, clear old linear audio/PDC and cannot save stale data", rejected);
        reopened.setStateInformation(state.getData(), int(state.getSize()));
        reopened.setStateInformation(legacy.getData(), int(legacy.getSize()));
        reopened.getStateInformation(again);
        check("legacy state explicitly replaces a prior linear mode with minimum phase and roundtrips byte for byte",
            reopened.stateWasAccepted() && reopened.phaseMode() == PhaseMode::minimumPhase
                && reopened.stateSaveSucceeded() && again == legacy);
        auto invalidOwner = std::make_unique<GraphicEqProcessor>(static_cast<PhaseMode>(3));
        auto& invalid = *invalidOwner;
        check("invalid constructor phase refuses configuration until a valid stopped mode is explicitly selected",
            !invalid.setCurve(flat, problem) && !invalid.isConfigured() && !invalid.isPrepared()
                && invalid.setPhaseMode(PhaseMode::linearPhase, problem) && invalid.setCurve(flat, problem));
    }
    liveCurveChecks(check);
    ProcessGraph insertion;
    auto trim = library.builtin("Trim"); const auto* original = trim->processor.get(); const auto anchor = trim->instanceId;
    insertion.lanes[0]->slots.push_back(std::move(trim));
    const auto insertionError = insertEqTextAt(insertion, anchor, text, "Inserted curve", 48000, 256);
    check("curve insertion uses shared graph without reloading existing processors", insertionError.isEmpty()
        && insertion.lanes.size() == 2 && insertion.lanes[0]->slots[0]->processor.get() == original
        && insertion.lanes[1]->slots.size() == 1 && insertion.lanes[1]->slots[0]->builtin == "graphic-eq");
    const auto before = juce::JSON::toString(insertion.session(&error));
    const auto rejected = insertEqTextAt(insertion, anchor, "GraphicEQ: invalid", "Bad", 48000, 256);
    check("rejected curve insertion preserves exact graph and original processor", rejected.isNotEmpty()
        && before == juce::JSON::toString(insertion.session(&error)) && insertion.lanes[0]->slots[0]->processor.get() == original);
    auto* report = new juce::DynamicObject; report->setProperty("cases", cases); report->setProperty("failed", failed);
    report->setProperty("worstAnalyticImpulseError", worst);
    return juce::var(report);
}
}
