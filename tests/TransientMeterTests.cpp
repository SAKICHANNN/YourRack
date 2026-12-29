#include "audio/PluginLibrary.h"
#include "audio/ChannelAlignmentProcessor.h"
#include "transport/WorkerControl.h"
#include <cmath>
#include <limits>

namespace aura
{
juce::var runTransientMeterTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](juce::String name, bool pass) {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", pass);
        cases.add(juce::var(row)); failed += !pass;
    };
    for (const double rate : {44100., 48000., 192000., 384000.}) {
        AudioPeakEnvelope meter; meter.update(1.f, 0.f);
        int remaining = int(rate / 10);
        while (remaining) { const int n = juce::jmin(remaining, 137); meter.update(0, AudioPeakEnvelope::releaseFactor(n, rate)); remaining -= n; }
        check("100ms has 2.4dB audio-time release at " + juce::String(rate),
            std::abs(20. * std::log10(meter.load()) + 2.4) < .0005);
        const float first = meter.load(), second = meter.load();
        check("interleaved readers cannot consume each other's peak", first == second && first > .75f);
        meter.reset(); check("reset clears the display independently of readers", meter.load() == 0);
        meter.update(std::numeric_limits<float>::quiet_NaN(), 1);
        check("invalid observations cannot light a stale peak", meter.load() == 0);
    }
    PluginLibrary library;
    for (const int factor : {1, 2, 4, 8}) {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        graph->lanes[0]->slots.push_back(library.builtin("Trim"));
        const bool ready = graph->setOversamplingFactor(factor).isEmpty() && graph->prepare(48000, 256).isEmpty();
        juce::AudioBuffer<float> input(2, 256), output(2, 256); input.clear(); output.clear();
        input.setSample(0, 0, .5f); input.setSample(1, 0, -.25f);
        if (ready) graph->process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        const float attack = graph->inputDisplayPeak.load(); input.clear();
        for (int block = 0; block < 10 && ready; ++block)
            graph->process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        const auto tag = juce::String(factor) + "x ";
        check(tag + "a transient remains visible after ten unobserved silent callbacks", ready && attack == .5f
            && graph->inputPeak == 0 && graph->sourcePeak == 0 && graph->inputDisplayPeak.load() > .42f
            && graph->lanes[0]->slots[0]->nodeDisplayPeak.load() > .1f && graph->outputDisplayPeak.load() > .1f);
        const double expected = .5 * std::pow(10., -24. * (10. * 256. / 48000.) / 20.);
        check(tag + "oversampling does not multiply the display release clock", std::abs(graph->inputDisplayPeak.load() - expected) < .000005);
        graph->stop();
        check(tag + "stop clears source, output, lane and machine display history", graph->inputDisplayPeak.load() == 0
            && graph->sourceDisplayPeak.load() == 0 && graph->outputDisplayPeak.load() == 0
            && graph->lanes[0]->displayPeak.load() == 0 && graph->lanes[0]->slots[0]->nodeDisplayPeak.load() == 0);
        const bool rearmed = graph->prepare(48000, 256).isEmpty(); input.setSample(0, 0, .5f);
        if (rearmed) graph->process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check(tag + "failed preparation clears previously lit display history", rearmed && graph->inputDisplayPeak.load() == .5f
            && graph->prepare(0, 256).isNotEmpty() && graph->inputDisplayPeak.load() == 0 && graph->master.displayPeak.load() == 0);
    }
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        graph->lanes[0]->slots.push_back(library.builtin("Trim"));
        std::vector<ProcessGraph::RouteConnection> routes{{"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}};
        const bool ready = graph->setRoutingConnections(routes).isEmpty() && graph->prepare(48000,256).isEmpty();
        auto& skipped = *graph->lanes[0]->slots[0];
        // Admitted stale raw publication on a disconnected node. Observation
        // history may decay; it must neither reattack nor rewrite raw data.
        skipped.nodePeak = .8f; skipped.nodeDisplayPeak.update(.8f, 0.f);
        juce::AudioBuffer<float> input(2,256), output(2,256); input.clear(); output.clear();
        for (int n=0;n<10 && ready;++n) graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
        check("skipped nodes decay their display without resurrecting or clearing raw observations", ready && skipped.nodePeak == .8f
            && skipped.nodeDisplayPeak.load() < .71f && skipped.nodeDisplayPeak.load() > .69f);
        juce::AudioBuffer<float> tooLarge(2,ProcessGraph::maxFrames+1); tooLarge.clear();
        graph->process(tooLarge.getArrayOfReadPointers(),2,tooLarge.getArrayOfWritePointers(),2,tooLarge.getNumSamples());
        check("rejected oversized callbacks cannot leave display history lit", graph->inputDisplayPeak.load() == 0
            && skipped.nodeDisplayPeak.load() == 0 && graph->outputDisplayPeak.load() == 0);
    }
    for (const bool precise : {false, true}) {
        auto effect = std::make_unique<ChannelAlignmentProcessor>(precise); effect->prepareToPlay(48000, 256);
        juce::AudioBuffer<float> block(2, 256); juce::MidiBuffer midi;
        for (int n = 0; n < 8; ++n) {
            for (int i = 0; i < 256; ++i) { block.setSample(0, i, .5f); block.setSample(1, i, .25f); }
            effect->processBlock(block, midi);
        }
        for (int n = 0; n < 3; ++n) { block.clear(); effect->processBlock(block, midi); }
        check(juce::String(precise ? "fractional" : "integer") + " alignment retains separate display peaks without changing raw peaks",
            effect->outputSamplePeak(0) >= 0 && effect->outputSamplePeak(1) >= 0
            && effect->outputSamplePeak(0) < .00001f && effect->outputSamplePeak(1) < .00001f
            && effect->outputDisplayPeak(0) > .45f && effect->outputDisplayPeak(1) > .22f);
        effect->reset(); check("alignment reset clears published display history", effect->outputDisplayPeak(0) < 0);
        effect->releaseResources(); check("alignment release keeps display unavailable", effect->outputDisplayPeak(1) < 0);
    }
    auto state = std::make_unique<control::Snapshot>(); state->revision = 1; state->laneCount = 1;
    state->inputPeak = .1f; state->meters.available = 1; state->meters.input = .75f;
    check("display metadata preserves raw input diagnosis and its distinct visible envelope", control::validateSnapshot(*state) == 0
        && state->inputPeak == .1f && control::displayPeak(*state, state->inputPeak, state->meters.input) == .75f);
    state->meters.input = 0; check("published silence never falls back to an older raw value", control::displayPeak(*state, .5f, 0) == 0);
    state->meters.slots[8][7] = std::numeric_limits<float>::quiet_NaN();
    check("even inactive display fields reject malformed observations", control::validateSnapshot(*state) != 0);
    state->meters.slots[8][7] = 0; state->meters.available = 2;
    check("unknown display metadata flags are rejected", control::validateSnapshot(*state) != 0);
    state->meters.available = 0;
    check("unpublished in-process fixtures retain their existing raw display fallback", control::validateSnapshot(*state) == 0
        && control::displayPeak(*state, .5f, 0) == .5f);
    auto* result = new juce::DynamicObject(); result->setProperty("cases", cases); result->setProperty("failed", failed);
    return juce::var(result);
}
}
