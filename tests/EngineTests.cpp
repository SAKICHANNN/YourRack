#include "audio/PluginLibrary.h"
#include "audio/MachineStorage.h"
#include "audio/SpectralProcessor.h"
#include "audio/ColorProcessor.h"
#include "audio/ParametricEqProcessor.h"
#include "audio/MatrixIrProcessor.h"
#include "audio/Vst3Identity.h"
#include <limits>
#include <stdexcept>
#include <iostream>
#include <complex>
#include <functional>
#include <numbers>
#include <thread>
#include <chrono>

namespace aura
{
juce::var runMidSideTests();
juce::var runTransientMeterTests();
class FixedDelay final : public EffectBase
{
  public:
    explicit FixedDelay(int n, float g = 1) : frames(n), gain(g)
    {
        setLatencySamples(n);
    }
    const juce::String getName() const override
    {
        return "Test delay";
    }
    void prepareToPlay(double, int) override
    {
        delay.prepare(frames);
    }
    void processBlock(juce::AudioBuffer<float> &b, juce::MidiBuffer &) override
    {
        delay.process(b, b.getNumSamples());
        b.applyGain(gain);
    }
    void getStateInformation(juce::MemoryBlock &) override {}
    void setStateInformation(const void *, int) override {}
    Delay delay;
    int frames;
    float gain;
};
class MatchTestOutput final : public EffectBase
{
  public:
    explicit MatchTestOutput(float value, bool pulse = false) : level(value), pulses(pulse) {}
    const juce::String getName() const override { return "Test match output"; }
    void prepareToPlay(double, int) override { position = 0; }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        for (int i = 0; i < buffer.getNumSamples(); ++i, ++position)
            for (int ch = 0; ch < 2; ++ch)
                buffer.setSample(ch, i, pulses && position % 16 != 0 ? 0 : level);
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    float level;
    bool pulses;
    uint64_t position = 0;
};
// Simple frequency-dependent fixture with an analytic transfer function,
// independent of the production K filters and processor coefficient designers.
class MatchTestDifference final : public EffectBase
{
  public:
    const juce::String getName() const override { return "Test first difference"; }
    void prepareToPlay(double, int) override { previous = {}; }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            const auto sample = buffer.getSample(ch, i);
            buffer.setSample(ch, i, .5f * (sample - previous[size_t(ch)]));
            previous[size_t(ch)] = sample;
        }
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    std::array<float, 2> previous{};
};
class MixerInputSquare final : public EffectBase
{
  public:
    const juce::String getName() const override { return "Test mixer square"; }
    void prepareToPlay(double, int) override { calls = 0; }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        ++calls;
        for (int channel = 0; channel < 2; ++channel) for (int frame = 0; frame < buffer.getNumSamples(); ++frame)
        {
            const auto value = buffer.getSample(channel, frame);
            buffer.setSample(channel, frame, value * value);
        }
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    int calls = 0;
};
static void runMixerInputChecks(PluginLibrary& library, const std::function<void(juce::String, bool)>& check)
{
    using Route = ProcessGraph::RouteConnection;
    const auto pair = [](std::vector<Route>& routes, const juce::String& from, const juce::String& to, int port = 0)
    { for (int channel = 0; channel < 2; ++channel) routes.push_back({from,channel,to,channel,port}); };
    auto graph = std::make_unique<ProcessGraph>(); graph->protection = false; graph->addLane();
    graph->lanes[0]->slots.push_back(library.builtin("Trim"));
    graph->lanes[1]->slots.push_back(library.builtin("Trim"));
    const auto source = graph->lanes[0]->instanceId, destination = graph->lanes[1]->instanceId;
    const auto send = graph->lanes[0]->slots[0]->instanceId, effect = graph->lanes[1]->slots[0]->instanceId;
    const auto inlet = juce::Uuid().toString();
    std::vector<Route> original;
    pair(original,"INPUT",source); pair(original,source,send); pair(original,"INPUT",effect);
    pair(original,effect,destination); pair(original,destination,"OUTPUT");
    bool ready = graph->setRoutingConnections(original).isEmpty();
    auto legacy = graph->session();
    legacy["lanes"][1].getDynamicObject()->setProperty("futureLane", "retain lane extension");
    legacy["routing"].getDynamicObject()->setProperty("futureRouting", "retain route extension");
    legacy["routing"]["connections"][0].getDynamicObject()->setProperty("futureCable", "retain cable extension");
    ready &= graph->loadSession(legacy, library).isEmpty();
    auto* machine = graph->lanes[1]->slots[0]->processor.get();
    const auto before = juce::JSON::toString(graph->session());
    const auto generation = graph->controlChangeGeneration();
    auto routes = original;
    routes.erase(std::remove_if(routes.begin(),routes.end(),[&](const auto& route) { return route.destination == effect; }),routes.end());
    pair(routes,"INPUT",inlet); pair(routes,send,inlet,1); pair(routes,inlet,effect);
    bool rejected = true;
    for (const auto& badId : {juce::String("INPUT"),source,send,juce::String("bad input")})
        rejected &= graph->setMixerInputRouting(1,badId,routes).isNotEmpty()
            && juce::JSON::toString(graph->session()) == before && graph->controlChangeGeneration() == generation;
    auto cycle = routes; pair(cycle,destination,inlet,2);
    rejected &= graph->setMixerInputRouting(1,inlet,cycle).isNotEmpty() && juce::JSON::toString(graph->session()) == before;
    auto presentation = graph->presentation();
    presentation.getDynamicObject()->setProperty("mode","invalid mode");
    check("invalid resident input presentation retains exact graph records and control generation",graph->setMixerInputRouting(1,inlet,routes,presentation).isNotEmpty()
        && juce::JSON::toString(graph->session()) == before && graph->controlChangeGeneration() == generation);
    check("resident mixer input rejected IDs feedback and missing endpoints preserve exact records controls and processors",ready && rejected
        && graph->lanes[1]->slots[0]->processor.get() == machine);
    presentation.getDynamicObject()->setProperty("mode","mixer");
    presentation.getDynamicObject()->setProperty("futurePresentation","retain atomic presentation");
    ready &= graph->setMixerInputRouting(1,inlet,routes,presentation).isEmpty();
    presentation.getDynamicObject()->setProperty("futurePresentation","caller later edit");
    const auto saved = graph->session();
    check("resident input presentation is adopted atomically and cloned from caller",saved["cabinetPresentation"]["futurePresentation"].toString() == "retain atomic presentation");
    const auto endpoints = graph->routingEndpoints();
    bool discovered = false, pureSum = false;
    for (const auto& endpoint : endpoints)
    {
        if (endpoint.id == destination) discovered = endpoint.inputEndpoint == inlet;
        if (endpoint.id == inlet) pureSum = endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane == -2 && endpoint.slot == -1 && endpoint.inputPorts == 8;
    }
    check("resident mixer input is an actual separate SUM bound to one unchanged channel fader",ready && discovered && pureSum
        && graph->routingConnections() == routes && graph->lanes[1]->slots[0]->processor.get() == machine
        && saved["lanes"][1]["futureLane"].toString() == "retain lane extension"
        && saved["routing"]["futureRouting"].toString() == "retain route extension"
        && saved["routing"]["connections"][0]["futureCable"].toString() == "retain cable extension");
    auto restored = std::make_unique<ProcessGraph>();
    check("resident mixer input feature and exact mono routes survive save reopen",restored->loadSession(saved,library).isEmpty()
        && restored->routingConnections() == routes && restored->session()["lanes"][1]["mixerInputId"].toString() == inlet
        && saved["requiredFeatures"].getArray() && saved["requiredFeatures"].getArray()->contains(juce::var("mixer-input-v1")));
    const auto sealed = juce::JSON::toString(graph->session());
    bool malformed = true;
    for (int variant = 0; variant < 6; ++variant)
    {
        auto document = saved.clone();
        if (variant == 0) document.getDynamicObject()->removeProperty("requiredFeatures");
        else if (variant == 1) document.getDynamicObject()->setProperty("schema",2);
        else if (variant == 2) document["lanes"][1].getDynamicObject()->setProperty("mixerInputId",source);
        else if (variant == 3) document["lanes"][1].getDynamicObject()->setProperty("mixerInputId",17);
        else if (variant == 4) document["master"].getDynamicObject()->setProperty("mixerInputId",juce::Uuid().toString());
        else document["requiredFeatures"].getArray()->add("mixer-input-v1");
        malformed &= graph->loadSession(document,library).isNotEmpty() && juce::JSON::toString(graph->session()) == sealed;
    }
    check("malformed resident mixer IDs ownership legacy schema and feature declarations fail without adopting any state",malformed);
    check("copied explicit channel does not alias its source resident SUM",restored->duplicateLane(1,library).isEmpty()
        && !restored->lanes[2]->sessionRecord.hasProperty("mixerInputId") && restored->lanes[1]->sessionRecord["mixerInputId"].toString() == inlet);
    check("removing resident SUM rejects dangling cables and then atomically removes its binding",graph->setMixerInputRouting(1,{},routes).isNotEmpty()
        && juce::JSON::toString(graph->session()) == sealed && graph->setMixerInputRouting(1,{},original).isEmpty()
        && !graph->lanes[1]->sessionRecord.hasProperty("mixerInputId") && graph->routingConnections() == original);
    ready &= graph->setMixerInputRouting(1,inlet,routes).isEmpty();
    check("explicit automatic-routing restoration removes resident SUM identity while preserving unknown lane record",graph->restoreAutomaticRouting().isEmpty()
        && !graph->hasExplicitRouting() && !graph->lanes[1]->sessionRecord.hasProperty("mixerInputId")
        && graph->session()["lanes"][1]["futureLane"].toString() == "retain lane extension");
    ready &= graph->setMixerInputRouting(1,inlet,routes).isEmpty();
    // This fixture is only an analytic PCM oracle. Persistence above uses real
    // built-in instances; the fixture is never saved or restored as a plugin.
    auto nonlinear = std::make_unique<MixerInputSquare>(); auto* square = nonlinear.get();
    graph->lanes[1]->slots[0]->processor = std::move(nonlinear);
    graph->lanes[0]->gainDb = -6.020599913f;
    graph->lanes[1]->gainDb = -12.041199826f;
    ready &= graph->setNodeGainDb(0,0,-6.020599913f) && graph->prepare(48000,256).isEmpty();
    const auto frozen = graph->routingConnections();
    check("prepared resident SUM refuses structural mutation",ready && graph->setMixerInputRouting(1,{},original).isNotEmpty()
        && graph->routingConnections() == frozen);
    const auto render = [&](float coefficient)
    {
        if (!ready) return false;
        juce::AudioBuffer<float> pcm(2,256); const int calls = square->calls;
        for (int block = 0; block < 8; ++block)
        {
            for (int channel = 0; channel < 2; ++channel) juce::FloatVectorOperations::fill(pcm.getWritePointer(channel),channel ? -.125f : .25f,256);
            graph->process(pcm.getArrayOfReadPointers(),2,pcm.getArrayOfWritePointers(),2,256);
        }
        bool correct = square->calls == calls + 8;
        for (int channel = 0; channel < 2; ++channel) for (int frame = 0; frame < 256; ++frame)
        {
            const float input = channel ? -.125f : .25f;
            correct &= std::abs(pcm.getSample(channel,frame) - coefficient * input * input) < 1.e-7f;
        }
        return correct;
    };
    check("destination sums ordinary input and post-fader send before one shared nonlinear insert and destination fader",render(.390625f));
    graph->noteControlChange(); graph->lanes[0]->gainDb = 0;
    check("source fader changes the real post-fader send before shared nonlinear processing",render(.5625f));
    graph->noteControlChange(); graph->lanes[0]->mute = true;
    check("source mute removes sent signal while destination ordinary input still crosses shared insert",render(.25f));
    graph->noteControlChange(); graph->lanes[1]->mute = true;
    check("destination mute silences ordinary and sent signal after the shared insert",render(0));
    graph->stop();
    graph->lanes[0]->mute = false; graph->lanes[1]->mute = false;
    graph->lanes[0]->gainDb = 0; graph->lanes[1]->gainDb = 0;
    graph->lanes[0]->slots[0]->processor = std::make_unique<FixedDelay>(17);
    graph->setNodeGainDb(0,0,0);
    ready = graph->prepare(48000,256).isEmpty() && graph->pdcLatency == 17;
    const auto sample = [](int position, int channel)
    { return position >= 0 && position < 80 ? std::ldexp(float(position % 7 - 3), channel ? -5 : -4) : 0.f; };
    bool aligned = ready; int offset = 0, packet = 0;
    const std::array<int,4> pattern{1,17,113,256};
    juce::AudioBuffer<float> signal(2,256);
    while (ready && offset < 400)
    {
        const int count = std::min(pattern[size_t(packet++ % 4)],400-offset);
        for (int channel=0; channel<2; ++channel) for (int frame=0; frame<count; ++frame)
            signal.setSample(channel,frame,sample(offset+frame,channel));
        graph->process(signal.getArrayOfReadPointers(),2,signal.getArrayOfWritePointers(),2,count);
        for (int channel=0; channel<2; ++channel) for (int frame=0; frame<count; ++frame)
        {
            const auto value = sample(offset+frame-17,channel);
            aligned &= signal.getSample(channel,frame) == 4.f*value*value;
        }
        offset += count;
    }
    check("resident SUM compensates delayed send before nonlinear shared insert across mixed packet sizes",aligned && offset==400);
    graph->stop();
}
// Keep these graph owners on the heap: the existing engine suite already has a
// large native frame, and each test needs independent delay/plugin histories.
static void runHostMixChecks(PluginLibrary& library, const std::function<void(juce::String, bool)>& check)
{
    const auto delaySlot = [](int frames, float gain)
    {
        auto slot = std::make_unique<Slot>();
        slot->processor = std::make_unique<FixedDelay>(frames, gain);
        return slot;
    };
    const auto signal = [](int frame, int channel)
    {
        if (frame < 0 || frame >= 257) return 0.0f;
        const auto left = std::ldexp(float(frame % 11 - 5), -5);
        return channel ? -.5f * left : left;
    };
    for (double rate : {48000.0, 384000.0}) for (bool onMaster : {false, true}) for (bool explicitWiring : {false, true})
    {
        bool exact = true;
        for (float mix : {0.0f, .25f, .5f, 1.0f})
        {
            auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
            (onMaster ? graph->master : *graph->lanes[0]).slots.push_back(delaySlot(17, -.5f));
            exact &= graph->setHostMix(onMaster ? -1 : 0, 0, mix);
            if (explicitWiring) exact &= graph->setRoutingConnections(graph->routingConnections()).isEmpty();
            const bool prepared = graph->prepare(rate, 256).isEmpty();
            exact &= prepared && graph->pdcLatency == 17;
            if (!prepared) continue;
            juce::AudioBuffer<float> input(2, 257), output(2, 257);
            const std::array<int, 4> pattern{1, 17, 71, 257};
            int offset = 0, packet = 0;
            while (offset < 293)
            {
                const int count = std::min(pattern[size_t(packet++ % pattern.size())], 293 - offset);
                for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < count; ++i)
                    input.setSample(ch, i, signal(offset + i, ch));
                auto& rendered = packet % 2 ? input : output;
                graph->process(input.getArrayOfReadPointers(), 2, rendered.getArrayOfWritePointers(), 2, count);
                // All factors and source samples are binary fractions. This
                // independent delayed scalar oracle therefore needs no epsilon.
                const float coefficient = 1.0f - 1.5f * mix;
                for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < count; ++i)
                    exact &= rendered.getSample(ch, i) == coefficient * signal(offset + i - 17, ch);
                offset += count;
            }
            exact &= graph->nonFiniteSamples.load() == 0;
            graph->stop();
        }
        check("HOST MIX aligned dry wet intermediate full tail and aliased PCM / " + juce::String(rate, 0)
              + (onMaster ? " MASTER" : " branch") + (explicitWiring ? " explicit" : " automatic"), exact);
    }
    for (bool onMaster : {false, true})
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        auto slot = delaySlot(7, -.5f); auto* processor = static_cast<FixedDelay*>(slot->processor.get());
        auto* machine = slot.get(); (onMaster ? graph->master : *graph->lanes[0]).slots.push_back(std::move(slot));
        bool correct = graph->setHostMix(onMaster ? -1 : 0, 0, .25f) && graph->prepare(8000, 256).isEmpty();
        juce::AudioBuffer<float> pcm(2, 257);
        const auto fill = [&](int count)
        { for (int ch = 0; ch < 2; ++ch) juce::FloatVectorOperations::fill(pcm.getWritePointer(ch), ch ? -.125f : .25f, count); };
        fill(257); graph->process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, 257);
        const auto segment = [&](float start, float target)
        {
            bool matched = true; int offset = 0, packet = 0;
            const std::array<int, 4> pattern{1, 17, 63, 149};
            while (offset < 193)
            {
                const int count = std::min(pattern[size_t(packet++ % pattern.size())], 193 - offset);
                fill(count); graph->process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, count);
                for (int i = 0; i < count; ++i)
                {
                    const double blend = start + (target - start) * std::min(1.0, double(offset + i + 1) / 160.0);
                    for (int ch = 0; ch < 2; ++ch)
                    {
                        const double dry = ch ? -.125 : .25;
                        matched &= std::abs(double(pcm.getSample(ch, i)) - dry * (1.0 - 1.5 * blend)) < 2e-6;
                    }
                }
                offset += count;
            }
            return matched;
        };
        correct &= graph->setHostMix(onMaster ? -1 : 0, 0, .75f) && segment(.25f, .75f);
        graph->noteControlChange(); machine->bypass = true;
        correct &= segment(.75f, 0);
        correct &= graph->setHostMix(onMaster ? -1 : 0, 0, .5f) && segment(0, 0) && machine->hostMix == .5f;
        graph->noteControlChange(); machine->bypass = false;
        correct &= segment(0, .5f);
        correct &= graph->setHostMix(onMaster ? -1 : 0, 0, 0) && segment(.5f, 0);
        const int previous = processor->delay.position;
        correct &= segment(0, 0) && processor->delay.position == (previous + 193) % 7;
        correct &= graph->setHostMix(onMaster ? -1 : 0, 0, 1) && segment(0, 1);
        check(juce::String("HOST MIX live 20ms stereo ramps bypass recall and zero-mix history / ")
              + (onMaster ? "MASTER" : "branch"), correct && graph->pdcLatency == 7 && graph->nonFiniteSamples == 0);
        graph->stop();
    }
    {
        auto graph = std::make_unique<ProcessGraph>();
        graph->lanes[0]->slots.push_back(library.builtin("Trim")); graph->master.slots.push_back(library.builtin("Trim"));
        const auto legacy = graph->session();
        check("HOST MIX default leaves old session field and feature absent", legacy["lanes"][0]["slots"][0]["hostMix"].isVoid()
              && legacy["master"]["slots"][0]["hostMix"].isVoid() && !legacy.hasProperty("requiredFeatures"));
        const auto generation = graph->controlChangeGeneration();
        const bool edits = graph->setHostMix(0, 0, .25f) && graph->setHostMix(-1, 0, .75f);
        const auto changed = graph->controlChangeGeneration();
        const bool unchanged = graph->setHostMix(0, 0, .25f) && graph->controlChangeGeneration() == changed;
        const auto nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
        check("HOST MIX setter validates range coordinates and idempotent generations", edits && unchanged && changed == generation + 2
              && !graph->setHostMix(0, 0, nan) && !graph->setHostMix(0, 0, inf) && !graph->setHostMix(0, 0, -.01f)
              && !graph->setHostMix(0, 0, 1.01f) && !graph->setHostMix(-2, 0, .5f) && !graph->setHostMix(0, 1, .5f)
              && graph->controlChangeGeneration() == changed && graph->lanes[0]->slots[0]->hostMix == .25f);
        auto document = graph->session();
        document["lanes"][0]["slots"][0].getDynamicObject()->setProperty("futureHost", "kept");
        auto restored = std::make_unique<ProcessGraph>();
        bool loaded = restored->loadSession(document, library).isEmpty();
        check("HOST MIX lane MASTER state roundtrip declares required semantics", loaded
              && restored->lanes[0]->slots[0]->hostMix == .25f && restored->master.slots[0]->hostMix == .75f
              && document["requiredFeatures"].isArray() && document["requiredFeatures"].getArray()->size() == 1
              && document["requiredFeatures"][0].toString() == "host-mix-v1"
              && restored->session()["lanes"][0]["slots"][0]["futureHost"].toString() == "kept");
        const auto before = juce::JSON::toString(restored->session());
        bool rejected = true;
        for (int variant = 0; variant < 10; ++variant)
        {
            auto invalid = document.clone(); auto* slotRecord = invalid["lanes"][0]["slots"][0].getDynamicObject();
            if (variant == 0) slotRecord->setProperty("hostMix", true);
            if (variant == 1) slotRecord->setProperty("hostMix", "0.5");
            if (variant == 2) slotRecord->setProperty("hostMix", juce::var());
            if (variant == 3) slotRecord->setProperty("hostMix", double(nan));
            if (variant == 4) slotRecord->setProperty("hostMix", double(inf));
            if (variant == 5) slotRecord->setProperty("hostMix", -.001);
            if (variant == 6) slotRecord->setProperty("hostMix", 1.001);
            if (variant == 7) invalid.getDynamicObject()->removeProperty("requiredFeatures");
            if (variant == 8) invalid["requiredFeatures"].getArray()->add("host-mix-v1");
            if (variant == 9) { slotRecord->setProperty("hostMix", 1); invalid["master"]["slots"][0].getDynamicObject()->setProperty("hostMix", 1); }
            rejected &= restored->loadSession(invalid, library).isNotEmpty() && juce::JSON::toString(restored->session()) == before;
        }
        check("HOST MIX malformed values missing duplicate or redundant feature reject atomically", rejected);
        loaded = restored->loadSession(legacy, library).isEmpty();
        check("HOST MIX old document resets ratios to full wet", loaded
              && restored->lanes[0]->slots[0]->hostMix == 1 && restored->master.slots[0]->hostMix == 1);
        auto missing = document.clone(); missing["lanes"][0]["slots"][0]["identity"].getDynamicObject()->setProperty("builtinVersion", 99);
        loaded = restored->loadSession(missing, library).isEmpty();
        const auto missingSaved = restored->session();
        check("HOST MIX missing provider retains ratio opaque state and semantic feature", loaded && restored->hasMissing()
              && restored->lanes[0]->slots[0]->hostMix == .25f && double(missingSaved["lanes"][0]["slots"][0]["hostMix"]) == .25
              && missingSaved["lanes"][0]["slots"][0]["state"].toString() == missing["lanes"][0]["slots"][0]["state"].toString()
              && missingSaved["requiredFeatures"][0].toString() == "host-mix-v1");
        check("HOST MIX missing provider copy preserves ratio", restored->duplicateLane(0, library).isEmpty()
              && restored->lanes[1]->slots[0]->hostMix == .25f && !restored->lanes[1]->slots[0]->processor);
        auto candidate = library.builtin("Trim"); juce::String error;
        const auto preview = restored->previewSlotEdit(0, 0, *candidate, &error);
        auto prospective = std::make_unique<ProcessGraph>();
        check("HOST MIX replacement preview recomputes feature without erasing other mixed slots", error.isEmpty()
              && prospective->loadSession(preview, library).isEmpty() && prospective->lanes[0]->slots[0]->processor
              && prospective->lanes[0]->slots[0]->hostMix == 1 && prospective->master.slots[0]->hostMix == .75f);
        // Test the no-other-mixed-slot case on a healthy graph so the declaration
        // cannot survive merely because it was copied from the previous record.
        auto single = std::make_unique<ProcessGraph>(); single->lanes[0]->slots.push_back(library.builtin("Trim")); single->setHostMix(0, 0, .5f);
        const auto neutralPreview = single->previewSlotEdit(0, 0, *candidate, &error);
        check("HOST MIX replacing last mixed slot removes required feature", error.isEmpty()
              && neutralPreview["requiredFeatures"].isArray() && neutralPreview["requiredFeatures"].getArray()->isEmpty()
              && prospective->loadSession(neutralPreview, library).isEmpty());
        graph->setHostMix(0, 0, 1); graph->setHostMix(-1, 0, 1);
        const auto neutral = graph->session();
        check("HOST MIX full wet removes feature and remains readable", neutral["requiredFeatures"].isVoid()
              && restored->loadSession(neutral, library).isEmpty());
        bool invalidDirect = true;
        for (float value : {nan, inf, -.01f, 1.01f})
        {
            graph->lanes[0]->slots[0]->hostMix = value;
            invalidDirect &= graph->session(&error).isVoid() && error.isNotEmpty() && graph->prepare(48000, 256).isNotEmpty();
        }
        check("HOST MIX invalid direct atomic cannot serialize or prepare", invalidDirect);
    }
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->lanes[0]->slots.push_back(library.builtin("Trim"));
        graph->setHostMix(0, 0, .375f);
        const auto* original = graph->lanes[0]->slots[0]->processor.get();
        juce::String id;
        const bool copied = graph->duplicateSlot(0, 0, -1, library, &id).isEmpty();
        check("HOST MIX single machine copy has independent ratio and processor", copied && graph->master.slots.size() == 1
              && graph->master.slots[0]->hostMix == .375f && graph->master.slots[0]->processor.get() != original
              && graph->setHostMix(-1, 0, .625f) && graph->lanes[0]->slots[0]->hostMix == .375f);
        const bool duplicated = graph->duplicateLane(0, library).isEmpty();
        check("HOST MIX bus copy and machine transfer retain ratio", duplicated
              && graph->lanes[1]->slots[0]->hostMix == .375f && graph->transferSlot(1, 0, -1).isEmpty()
              && graph->master.slots.back()->hostMix == .375f);
    }
    {
        bool finite = true;
        for (float mix : {0.0f, .25f, .5f, 1.0f})
        {
            auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
            graph->lanes[0]->slots.push_back(delaySlot(0, -1));
            finite &= graph->setHostMix(0, 0, mix) && graph->prepare(48000, 256).isEmpty();
            juce::AudioBuffer<float> pcm(2, 17);
            const auto maximum = std::numeric_limits<float>::max();
            juce::FloatVectorOperations::fill(pcm.getWritePointer(0), maximum, 17);
            juce::FloatVectorOperations::fill(pcm.getWritePointer(1), -maximum, 17);
            graph->process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, 17);
            for (int i = 0; i < 17; ++i)
                finite &= pcm.getSample(0, i) == (1.0f - 2.0f * mix) * maximum
                    && pcm.getSample(1, i) == -(1.0f - 2.0f * mix) * maximum;
            finite &= graph->nonFiniteSamples == 0;
            graph->stop();
        }
        check("HOST MIX finite opposed endpoints stay finite at stationary intermediate ratios", finite);
    }
}
// A plugin can change an opaque programme/IR without exposing any parameter.
// Exercise the real JUCE listener path and resulting production output, not a
// host-side noteControlChange() substitute or a serialized state comparison.
static void runPluginStateMatchChecks(const std::function<void(juce::String, bool)>& check)
{
    class OpaqueGain final : public EffectBase
    {
      public:
        const juce::String getName() const override { return "Opaque programme gain"; }
        void prepareToPlay(double, int) override {}
        void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override { buffer.applyGain(gain); }
        void getStateInformation(juce::MemoryBlock& state) override { state.replaceAll(&gain, sizeof(gain)); }
        void setStateInformation(const void*, int) override {}
        void announce(float next, const juce::AudioProcessorListener::ChangeDetails& details)
        { gain = next; updateHostDisplay(details); }
        float gain = 2;
    };
    constexpr int rate = 48000;
    const auto feed = [](ProcessGraph& graph, int frames, uint64_t& sourceFrame)
    {
        juce::AudioBuffer<float> buffer(2, 257);
        std::array<float, 2> last{};
        while (frames > 0)
        {
            const int count = std::min(frames, 257);
            // Periodic tone keeps the K-weighted comparison above its gate.
            const auto start = sourceFrame;
            for (int i = 0; i < count; ++i)
            {
                const auto value = float(.1 * std::sin(2 * std::numbers::pi * 1000 * double(start + uint64_t(i)) / rate));
                buffer.setSample(0, i, value); buffer.setSample(1, i, -.5f * value);
            }
            graph.process(buffer.getArrayOfReadPointers(), 2, buffer.getArrayOfWritePointers(), 2, count);
            last = {buffer.getSample(0, count - 1), buffer.getSample(1, count - 1)};
            frames -= count; sourceFrame += uint64_t(count);
        }
        return last;
    };
    for (bool loudness : {false, true}) for (bool master : {false, true})
        for (bool nonParameter : {false, true}) for (int phase = 0; phase < 4; ++phase)
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        auto slot = std::make_unique<Slot>(); auto effect = std::make_unique<OpaqueGain>(); auto* opaque = effect.get();
        slot->processor = std::move(effect);
        (master ? graph->master : *graph->lanes[0]).slots.push_back(std::move(slot));
        const auto label = juce::String("plugin-state match / ") + (loudness ? "LUFS" : "RMS")
            + (master ? " / MASTER" : " / branch") + (nonParameter ? " / opaque" : " / programme")
            + " / phase" + juce::String(phase);
        uint64_t sourceFrame = 0;
        bool ready = graph->prepare(rate, 257).isEmpty(); graph->running = true;
        ready &= loudness ? graph->requestLoudnessMatch() : graph->requestRmsMatch();
        const int captureFrames = int(rate * (loudness ? 3.5 : 1.5));
        feed(*graph, phase == 0 ? rate / 2 + 257 : captureFrames, sourceFrame);
        ProcessGraph::RmsMatch result;
        if (phase > 0) ready &= graph->readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::none
            && std::abs(result.differenceDb - 20 * std::log10(2.)) < 1e-5;
        if (phase >= 2) { ready &= graph->applyRmsMatch(); feed(*graph, rate / 50, sourceFrame); }
        check(label + " prepares actual comparison", ready);
        const auto generation = graph->controlChangeGeneration();
        const auto details = nonParameter ? juce::AudioProcessorListener::ChangeDetails{}.withNonParameterStateChanged(true)
                                          : juce::AudioProcessorListener::ChangeDetails{}.withProgramChanged(true);
        const auto notify = [&]
        {
            opaque->announce(.5f, details);
            if (phase == 3) opaque->announce(2, details); // ABA between audio callbacks.
        };
        // No concurrent gain access: joined before the next process callback.
        if (phase % 2) { std::thread worker(notify); worker.join(); } else notify();
        check(label + " announced change invalidates generation immediately", graph->controlChangeGeneration() != generation);
        check(label + " state-only notification does not request latency restart", !graph->repreparePending() && !graph->needsReprepare());
        if (phase > 0)
            check(label + " completed old result cannot be applied", graph->readRmsMatch(result)
                  && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph->applyRmsMatch());
        const auto rendered = feed(*graph, rate / 50 + 257, sourceFrame);
        check(label + " no stale attenuation survives the normal smoothing interval", graph->rmsMatchWetTrimDb() == 0
              && graph->rmsMatchReferenceTrimDb() == 0);
        const auto lastFrame = sourceFrame - 1;
        const auto expected = float(.1 * std::sin(2 * std::numbers::pi * 1000 * double(lastFrame) / rate)) * (phase == 3 ? 2.f : .5f);
        check(label + " actual new programme PCM is not attenuated by the old match",
              std::abs(rendered[0] - expected) < 2e-7f && std::abs(rendered[1] + .5f * expected) < 2e-7f);
        if (phase == 0)
            check(label + " in-flight measurement terminates changed", graph->readRmsMatch(result)
                  && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph->applyRmsMatch());
        graph->stop();
    }
    for (bool titleOnly : {false, true})
    {
        auto graph = std::make_unique<ProcessGraph>(); auto slot = std::make_unique<Slot>();
        auto effect = std::make_unique<OpaqueGain>(); auto* opaque = effect.get(); slot->processor = std::move(effect);
        graph->lanes[0]->slots.push_back(std::move(slot));
        uint64_t sourceFrame = 0;
        bool valid = graph->prepare(rate, 257).isEmpty(); graph->running = true;
        valid &= graph->requestRmsMatch(); feed(*graph, rate * 3 / 2, sourceFrame); valid &= graph->applyRmsMatch();
        const auto generation = graph->controlChangeGeneration(); const auto trim = graph->rmsMatchWetTrimDb();
        opaque->announce(2, juce::AudioProcessorListener::ChangeDetails{}.withParameterInfoChanged(titleOnly));
        ProcessGraph::RmsMatch result;
        valid &= graph->controlChangeGeneration() == generation && graph->readRmsMatch(result)
            && result.issue == ProcessGraph::RmsMatchIssue::none && graph->rmsMatchWetTrimDb() == trim
            && trim < -6 && !graph->repreparePending() && !graph->needsReprepare();
        check(juce::String("plugin-state match / non-audio notification preserves comparison / ") + (titleOnly ? "titles" : "empty"), valid);
        graph->stop();
    }
}
// Qualify the new machine through the same provider, routing, state and
// comparison path used by system output. FIR fidelity has separate analytic
// tests; this oracle checks graph mixing/delay using the admitted impulse.
static void runLinearParametricGraphChecks(PluginLibrary& library,
    const std::function<void(juce::String, bool)>& check)
{
    const auto* descriptor = PluginLibrary::findBuiltin("parametric-eq-linear");
    check("linear PEQ has a distinct versioned provider without an asset requirement", descriptor
        && descriptor->version == 1 && !descriptor->requiresAsset && !PluginLibrary::findBuiltin("parametric-eq-linear", 2));
    for (const bool shorter : {false, true}) for (const double rate : {48000., 96000.}) for (const bool cables : {false, true})
    for (const int mode : {0, 1, 2})
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        const auto id = shorter ? "parametric-eq-linear-short" : "parametric-eq-linear";
        auto slot = library.builtin(id);
        auto* eq = dynamic_cast<ParametricEqProcessor*>(slot->processor.get());
        eq->setParameterPlain("preamp", -3); eq->setParameterPlain("band3Gain", -6);
        slot->hostMix = mode == 1 ? .35f : 1.f; slot->bypass = mode == 2;
        graph->lanes[0]->slots.push_back(std::move(slot));
        graph->addLane(); graph->lanes[1]->gainDb = -12;
        bool good = !cables || graph->setRoutingConnections(graph->routingConnections()).isEmpty();
        good &= graph->prepare(rate, 257).isEmpty();
        const auto taps = eq->linearPreparedImpulse(); const int latency = eq->getLatencySamples();
        good &= eq->isPrepared() && latency > 256 && graph->pdcLatency == latency
            && graph->preparedInputHistory().kind == PreparedInputHistory::Kind::finite
            && graph->preparedInputHistory().samples >= eq->preparedInputHistorySamples();
        const double wet = mode == 2 ? 0. : mode == 1 ? double(.35f) : 1.;
        const double branch = std::pow(10., -12. / 20.);
        const auto at = [&](int n, int ch)
        {
            const int time = n - (ch ? 17 : 0);
            double response = time >= 256 && size_t(time - 256) < taps.size() ? wet * taps[size_t(time - 256)] : 0.;
            if (time == latency) response += 1. - wet + branch;
            return response * (ch ? -.0625 : .125);
        };
        juce::AudioBuffer<float> input(2, 257), output(2, 257);
        const std::array<int, 4> pattern{1, 17, 71, 257}; int cursor = 0, packet = 0;
        const int total = int(taps.size()) + 256 + 37;
        while (good && cursor < total)
        {
            const int count = std::min(pattern[size_t(packet++ % pattern.size())], total - cursor); input.clear();
            if (cursor == 0) input.setSample(0, 0, .125f);
            if (cursor <= 17 && cursor + count > 17) input.setSample(1, 17 - cursor, -.0625f);
            auto& rendered = packet % 2 ? input : output;
            graph->process(input.getArrayOfReadPointers(), 2, rendered.getArrayOfWritePointers(), 2, count);
            for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < count; ++n)
                good &= std::isfinite(rendered.getSample(ch, n)) && std::abs(rendered.getSample(ch, n) - at(cursor + n, ch)) < 2e-6;
            cursor += count;
        }
        juce::String error; const auto session = graph->session(&error); graph->stop();
        auto restored = std::make_unique<ProcessGraph>();
        good &= error.isEmpty() && session.isObject() && restored->loadSession(session, library).isEmpty()
            && !restored->hasMissing() && restored->prepare(rate, 257).isEmpty();
        auto* copy = dynamic_cast<ParametricEqProcessor*>(restored->lanes[0]->slots[0]->processor.get());
        good &= copy && copy->phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase
            && copy->prefersShorterFir() == shorter && restored->lanes[0]->slots[0]->builtin == id
            && copy->settings() == eq->settings() && restored->pdcLatency == latency && copy->linearPreparedImpulse() == taps;
        restored->stop();
        check(juce::String(shorter ? "short linear PEQ" : "linear PEQ") + " real stereo graph/full impulse/parallel PDC/host mix/bypass/reload " + juce::String(rate, 0)
            + (cables ? " cables / " : " automatic / ") + juce::String(mode), good);
    }
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        graph->lanes[0]->slots.push_back(library.builtin("parametric-eq-linear"));
        auto* eq = static_cast<ParametricEqProcessor*>(graph->lanes[0]->slots[0]->processor.get());
        bool good = graph->prepare(8000, 256).isEmpty(); graph->running = true;
        juce::AudioBuffer<float> buffer(2, 256);
        const auto feed = [&]
        {
            for (int n = 0; n < 256; ++n) { buffer.setSample(0, n, .1f); buffer.setSample(1, n, -.05f); }
            graph->process(buffer.getArrayOfReadPointers(), 2, buffer.getArrayOfWritePointers(), 2, 256);
        };
        good &= graph->requestRmsMatch(); for (int n = 0; n < 100; ++n) feed();
        good &= graph->rmsMatchState() == ProcessGraph::RmsMatchState::completed && graph->applyRmsMatch();
        eq->setParameterPlain("preamp", -6); feed();
        good &= graph->rmsMatchReferenceTrimDb() == 0 && graph->rmsMatchWetTrimDb() == 0;
        juce::String saveError; const auto pendingSave = graph->workerSession(&saveError);
        check("linear PEQ graph refuses a session claiming an unapplied target", pendingSave.isVoid() && saveError.contains("not fully applied"));
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        bool sawBackgroundChange = false;
        while (eq->linearEditPending() && std::chrono::steady_clock::now() < limit)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const auto before = graph->controlChangeGeneration(); feed();
            sawBackgroundChange |= graph->controlChangeGeneration() != before;
        }
        good &= sawBackgroundChange && eq->linearRequestedIsAudible() && !graph->repreparePending() && !graph->needsReprepare();
        good &= graph->requestRmsMatch(); for (int n = 0; n < 100; ++n) feed();
        ProcessGraph::RmsMatch measured;
        good &= graph->readRmsMatch(measured) && measured.issue == ProcessGraph::RmsMatchIssue::none
            && std::abs(measured.differenceDb + 6.) < .001 && graph->applyRmsMatch();
        check("linear PEQ background design/adoption invalidates old match then permits the new actual PCM match", good);
        graph->stop();
    }
}
class PluginOutputFault final : public EffectBase
{
  public:
    const juce::String getName() const override { return "Output fault fixture"; }
    void prepareToPlay(double, int) override
    { if (failPreparation) throw std::runtime_error("late preparation failure"); }
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        ++calls;
        if (inject) buffer.setSample(0, buffer.getNumSamples() / 2, badSample);
    }
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    float badSample = std::numeric_limits<float>::quiet_NaN();
    bool inject = false, failPreparation = false;
    int calls = 0;
};

static void runPluginOutputChecks(const std::function<void(juce::String, bool)>& check)
{
    const auto add = [](Lane& lane)
    {
        auto slot = std::make_unique<Slot>();
        auto processor = std::make_unique<PluginOutputFault>();
        auto* raw = processor.get(); slot->processor = std::move(processor);
        lane.slots.push_back(std::move(slot)); return raw;
    };
    const auto render = [](ProcessGraph& graph, float left = .125f)
    {
        std::array<float, 64> inL, inR, outL, outR;
        inL.fill(left); inR.fill(.25f); outL.fill(-1); outR.fill(-1);
        const float* in[]{inL.data(), inR.data()}; float* out[]{outL.data(), outR.data()};
        graph.process(in, 2, out, 2, 64);
        return std::array{outL, outR};
    };
    const auto silent = [](const auto& pcm)
    { return std::all_of(pcm.begin(), pcm.end(), [](const auto& ch)
        { return std::all_of(ch.begin(), ch.end(), [](float x) { return x == 0; }); }); };
    for (int variant = 0; variant < 6; ++variant)
    {
        ProcessGraph graph; graph.protection = false;
        auto& lane = variant == 5 ? graph.master : *graph.lanes[0];
        auto* provider = add(lane); auto& slot = *lane.slots[0];
        if (variant == 3) slot.bypass = true;
        if (variant == 4) slot.hostMix = 0;
        provider->badSample = variant == 1 ? std::numeric_limits<float>::infinity()
            : variant == 2 ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN();
        bool ok = graph.prepare(48000, 256).isEmpty();
        auto healthy = render(graph);
        ok &= !graph.hasPluginFailure() && healthy[0][0] == .125f && healthy[1][0] == .25f;
        provider->inject = true;
        const auto bad = render(graph);
        ok &= silent(bad) && graph.hasPluginFailure() && slot.nonFiniteOutput.load()
            && slot.nodePeak.load() == 0 && graph.nonFiniteSamples.load() == 1
            && graph.pluginFailure() == "Plugin returned non-finite programme audio: Output fault fixture.";
        const int calls = provider->calls;
        provider->inject = false; slot.bypass = false; slot.hostMix = .5f;
        ok &= silent(render(graph)) && graph.hasPluginFailure() && provider->calls == calls;
        graph.release();
        ok &= graph.hasPluginFailure() && graph.pluginFailure().contains("non-finite");
        ok &= graph.prepare(0, 256).isNotEmpty() && graph.hasPluginFailure();
        // A later slot fails after this slot prepared: preparation is atomic
        // with respect to clearing the old diagnosis, not per-slot.
        auto* later = add(graph.master); later->failPreparation = true;
        ok &= graph.prepare(48000, 256).isNotEmpty() && graph.hasPluginFailure();
        later->failPreparation = false; slot.hostMix = 1;
        ok &= graph.prepare(48000, 256).isEmpty() && !graph.hasPluginFailure()
            && graph.pluginFailure().isEmpty();
        healthy = render(graph);
        ok &= healthy[0][0] == .125f && healthy[1][0] == .25f;
        check("raw plugin output fault is whole-block, sticky and success-reset variant " + juce::String(variant), ok);
    }
    {
        ProcessGraph graph; graph.protection = false; add(*graph.lanes[0]);
        bool ok = graph.prepare(48000, 256).isEmpty();
        const auto sanitized = render(graph, std::numeric_limits<float>::quiet_NaN());
        ok &= !graph.hasPluginFailure() && graph.nonFiniteSamples.load() == 64
            && sanitized[0][0] == 0 && sanitized[1][0] == .25f;
        const auto finite = render(graph, 2.f);
        ok &= !graph.hasPluginFailure() && finite[0][0] == 2.f && finite[1][0] == .25f;
        check("input sanitation and finite floating-point headroom do not latch plugin failure", ok);
    }
}

juce::var runEngineTests()
{
    juce::Array<juce::var> cases;
    int failed = 0;
    const bool trace = juce::SystemStats::getEnvironmentVariable("AURA_TEST_TRACE", {}) == "1";
    auto check = [&](juce::String name, bool passed)
    {
        if (trace) std::cerr << name << ": " << (passed ? "PASS" : "FAIL") << std::endl;
        auto *o = new juce::DynamicObject();
        o->setProperty("name", name);
        o->setProperty("passed", passed);
        cases.add(juce::var(o));
        if (!passed)
            ++failed;
    };
    auto near = [](float a, float b) { return std::abs(a - b) < 0.00002f; };
    runPluginOutputChecks(check);
    if (const auto meters = runTransientMeterTests(); const auto* rows = meters["cases"].getArray())
        for (const auto& row : *rows) check("transient meter: " + row["name"].toString(), bool(row["passed"]));
    else check("transient meter result exists", false);
    if (const auto matrix = runMidSideTests(); const auto* entries = matrix["cases"].getArray())
        for (const auto& entry : *entries) check("mid-side: " + entry["name"].toString(), bool(entry["passed"]));
    else check("mid-side: valid case result", false);
    PluginLibrary library;
    runHostMixChecks(library, check);
    runMixerInputChecks(library, check);
    runLinearParametricGraphChecks(library, check);
    runPluginStateMatchChecks(check);
    {
        using Mode = ProcessGraph::OutputGuardMode;
        ProcessGraph legacy, opted, restored;
        const bool legacyReady = legacy.prepare(48000, 256).isEmpty();
        check("absent output guard mode preserves legacy zero PDC and hard clip semantics", legacyReady
            && legacy.getOutputGuardMode() == Mode::hardClip && legacy.pdcLatency == 0
            && !legacy.session()["processing"].hasProperty("outputGuardMode"));
        const bool configured = opted.setOutputGuardMode(Mode::lookahead).isEmpty()
            && opted.setOversamplingFactor(2).isEmpty();
        const auto saved = opted.session();
        const auto* features = saved["requiredFeatures"].getArray();
        check("opt-in output guard roundtrips with both required processing features", configured
            && saved["processing"]["outputGuardMode"].toString() == "lookahead" && features && features->size() == 2
            && (*features)[0].toString() == "fullchain-oversampling-v1" && (*features)[1].toString() == "output-lookahead-v1"
            && restored.loadSession(saved, library).isEmpty() && restored.getOutputGuardMode() == Mode::lookahead
            && restored.getOversamplingFactor() == 2);
        bool rejected = true;
        for (int variant = 0; variant < 6; ++variant)
        {
            auto damaged = saved.clone();
            if (variant == 0) damaged["processing"].getDynamicObject()->setProperty("outputGuardMode", "truepeak");
            if (variant == 1) damaged["processing"].getDynamicObject()->setProperty("outputGuardMode", false);
            if (variant == 2) damaged.getDynamicObject()->setProperty("requiredFeatures", juce::var(juce::Array<juce::var>{"fullchain-oversampling-v1"}));
            if (variant == 3) damaged["processing"].getDynamicObject()->setProperty("outputGuardMode", "clip");
            if (variant == 4) damaged["requiredFeatures"].getArray()->add("output-lookahead-v1");
            if (variant == 5) damaged["requiredFeatures"].getArray()->add("future-unknown-output");
            const auto before = juce::JSON::toString(restored.session());
            rejected &= restored.loadSession(damaged, library).isNotEmpty() && before == juce::JSON::toString(restored.session());
        }
        check("malformed output modes feature mismatches duplicates and unknown features retain current graph", rejected);
        bool stoppedOnly = restored.prepare(48000, 256).isEmpty()
            && restored.setOutputGuardMode(Mode::hardClip).isNotEmpty() && restored.getOutputGuardMode() == Mode::lookahead;
        restored.stop(); restored.running = true;
        stoppedOnly &= restored.setOutputGuardMode(Mode::hardClip).isNotEmpty(); restored.running = false;
        stoppedOnly &= restored.setOutputGuardMode(static_cast<Mode>(99)).isNotEmpty()
            && restored.setOutputGuardMode(Mode::hardClip).isEmpty() && restored.getOutputGuardMode() == Mode::hardClip;
        check("output guard mode changes require released owner and reject invalid enum", stoppedOnly);
    }
    {
        using Pcm = std::array<std::vector<float>, 2>;
        auto render = [](ProcessGraph& graph, Pcm input, bool irregular, bool alias = false)
        {
            Pcm output{std::vector<float>(input[0].size()), std::vector<float>(input[0].size())};
            const std::array<int, 5> lengths{1, 137, 256, 31, 503};
            size_t offset = 0, packet = 0;
            while (offset < input[0].size())
            {
                const int count = int(std::min(input[0].size() - offset, size_t(irregular ? lengths[packet++ % lengths.size()] : 256)));
                const float* in[]{input[0].data() + offset, input[1].data() + offset};
                float* out[]{(alias ? input[0] : output[0]).data() + offset, (alias ? input[1] : output[1]).data() + offset};
                graph.process(in, 2, out, 2, count); offset += size_t(count);
            }
            return alias ? input : output;
        };
        auto bitsEqual = [](const Pcm& a, const Pcm& b)
        {
            for (size_t ch = 0; ch < 2; ++ch) for (size_t i = 0; i < a[ch].size(); ++i)
                if (std::bit_cast<uint32_t>(a[ch][i]) != std::bit_cast<uint32_t>(b[ch][i])) return false;
            return true;
        };
        Pcm quiet{std::vector<float>(4096), std::vector<float>(4096)};
        for (size_t i = 0; i < quiet[0].size(); ++i)
        { quiet[0][i] = float(.1 * std::sin(double(i) * .071)); quiet[1][i] = i % 19 == 0 ? -0.0f : -.25f * quiet[0][i]; }
        ProcessGraph quietBaseline; quietBaseline.protection = false;
        const bool baselineReady = quietBaseline.prepare(48000, 512).isEmpty();
        const auto originalQuiet = render(quietBaseline, quiet, true);
        Pcm delayed{std::vector<float>(4096), std::vector<float>(4096)};
        for (size_t ch = 0; ch < 2; ++ch) for (size_t i = 144; i < quiet[ch].size(); ++i) delayed[ch][i] = originalQuiet[ch][i - 144];
        bool quietExact = baselineReady;
        for (bool protecting : {false, true})
        {
            ProcessGraph graph; graph.protection = protecting;
            quietExact &= graph.setOutputGuardMode(ProcessGraph::OutputGuardMode::lookahead).isEmpty() && graph.prepare(48000, 512).isEmpty()
                && graph.pdcLatency == 144 && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::unknown
                && graph.preparedInputHistory().samples == 0 && graph.preparedInputHistory().warmupCoverageSamples == 288;
            quietExact &= bitsEqual(render(graph, quiet, true, protecting), delayed);
            float* missing[]{nullptr, nullptr}; const float* last[]{quiet[0].data(), quiet[1].data()};
            graph.process(last, 2, missing, 2, 31);
        }
        check("lookahead quiet ON and OFF are bit-exact aligned delay including input alias and null outputs", quietExact);
        Pcm hot{std::vector<float>(8192), std::vector<float>(8192)};
        for (size_t i = 0; i < hot[0].size(); ++i)
        { hot[0][i] = float(.75 * std::sin(double(i) * .109)); hot[1][i] = -.25f * hot[0][i]; }
        ProcessGraph whole, split, clipped, raw; raw.protection = false;
        for (auto* item : {&whole, &split, &clipped, &raw}) item->master.gainDb = 6.020599913f;
        const bool ready = whole.setOutputGuardMode(ProcessGraph::OutputGuardMode::lookahead).isEmpty()
            && split.setOutputGuardMode(ProcessGraph::OutputGuardMode::lookahead).isEmpty()
            && whole.prepare(48000, 512).isEmpty() && split.prepare(48000, 512).isEmpty()
            && clipped.prepare(48000, 512).isEmpty() && raw.prepare(48000, 512).isEmpty();
        const auto a = render(whole, hot, false), b = render(split, hot, true), old = render(clipped, hot, false), originalHot = render(raw, hot, false);
        bool bounded = true, linked = true, legacyChangedRatio = false;
        const float ceiling = float(std::pow(10.0, -1.0 / 20.0));
        for (size_t i = 0; i < a[0].size(); ++i)
        {
            bounded &= std::isfinite(a[0][i]) && std::isfinite(a[1][i]) && std::abs(a[0][i]) <= ceiling && std::abs(a[1][i]) <= ceiling;
            linked &= std::abs(a[1][i] + .25f * a[0][i]) <= 2e-7f;
            legacyChangedRatio |= std::abs(old[1][i] + .25f * old[0][i]) > .01f;
        }
        check("final sample guard bounds post-MASTER overload and preserves stereo ratio where hard clip alters it", ready && bounded && linked && legacyChangedRatio
            && whole.clipped && whole.outputPeak > 1);
        check("final guard PCM is independent of callback partition", ready && bitsEqual(a, b));
        whole.protection = false; render(whole, hot, false);
        const auto bypassed = render(whole, hot, false); bool dryExact = true;
        for (size_t ch = 0; ch < 2; ++ch) for (size_t i = 144; i < hot[ch].size(); ++i)
            dryExact &= std::bit_cast<uint32_t>(bypassed[ch][i]) == std::bit_cast<uint32_t>(originalHot[ch][i - 144]);
        whole.protection = true; const auto enabling = render(whole, hot, true); bool transitionSafe = true, steadySafe = true;
        for (size_t i = 0; i < enabling[0].size(); ++i) for (size_t ch = 0; ch < 2; ++ch)
        { transitionSafe &= std::abs(enabling[ch][i]) <= 1; if (i >= 960) steadySafe &= std::abs(enabling[ch][i]) <= ceiling; }
        check("protection toggles retain PDC and dry history with full-scale enable cap then sample ceiling", dryExact && transitionSafe && steadySafe && whole.pdcLatency == 144);
    }
    {
        // One real schema3 / 4x route: final guard must follow downsampling and
        // the shared reference blend, without adding its delay to reference twice.
        ProcessGraph graph, baseline;
        bool ready = true;
        for (auto* item : {&graph, &baseline})
        {
            item->protection = false; item->master.gainDb = -6.020599913f;
            item->lanes[0]->slots.push_back(library.builtin("Trim"));
            ready &= item->setRoutingConnections(item->routingConnections()).isEmpty() && item->setOversamplingFactor(4).isEmpty();
        }
        ready &= graph.setOutputGuardMode(ProcessGraph::OutputGuardMode::lookahead).isEmpty()
            && graph.prepare(48000, 256).isEmpty() && baseline.prepare(48000, 256).isEmpty();
        check("explicit oversampled graph reports shared final base-rate delay and unknown release history", ready
            && graph.hasExplicitRouting() && graph.pdcLatency == baseline.pdcLatency + 144
            && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::unknown
            && graph.preparedInputHistory().warmupCoverageSamples == baseline.preparedInputHistory().warmupCoverageSamples + 288);
        graph.referenceInput = true; baseline.referenceInput = true;
        juce::AudioBuffer<float> input(2, 256), a(2, 256), b(2, 256); input.clear();
        for (int i = 0; i < 8; ++i)
        { graph.process(input.getArrayOfReadPointers(), 2, a.getArrayOfWritePointers(), 2, 256); baseline.process(input.getArrayOfReadPointers(), 2, b.getArrayOfWritePointers(), 2, 256); }
        const int expected = graph.pdcLatency; int observed = -1; bool amplitude = false;
        input.setSample(0, 0, .5f); input.setSample(1, 0, -.25f);
        for (int block = 0; block < 16; ++block)
        {
            graph.process(input.getArrayOfReadPointers(), 2, a.getArrayOfWritePointers(), 2, 256); input.clear();
            for (int i = 0; i < 256; ++i) if (a.getSample(0, i) != 0)
            { if (observed < 0) observed = block * 256 + i; amplitude |= near(a.getSample(0, i), .25f) && near(a.getSample(1, i), -.125f); }
        }
        check("reference in explicit 4x graph reaches shared guard once and retains MASTER gain", ready && observed == expected && amplitude);
        graph.master.gainDb = 6.020599913f; graph.protection = true;
        juce::FloatVectorOperations::fill(input.getWritePointer(0), .75f, 256);
        juce::FloatVectorOperations::fill(input.getWritePointer(1), -.1875f, 256);
        for (int block = 0; block < 16; ++block)
            graph.process(input.getArrayOfReadPointers(), 2, a.getArrayOfWritePointers(), 2, 256);
        check("explicit 4x original audition is protected after MASTER with linked sample ceiling", ready
            && std::abs(a.getSample(0, 255)) <= float(std::pow(10.0, -1.0 / 20.0))
            && near(a.getSample(1, 255), -.25f * a.getSample(0, 255)) && graph.clipped && graph.outputPeak > 1);
    }
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        auto* original = graph.lanes[0]->slots[0].get();
        auto* parameter = original->processor->getParameters()[0]; parameter->setValueNotifyingHost(.25f);
        original->nodeGainDb = -7.5f; original->bypass = true;
        original->sessionRecord = juce::var(new juce::DynamicObject());
        original->sessionRecord.getDynamicObject()->setProperty("futureCopy", "retained slot extension");
        original->identity.getDynamicObject()->setProperty("futureIdentity", "retained identity extension");
        original->locator.getDynamicObject()->setProperty("futureLocator", "retained locator extension");
        const auto wires = graph.routingConnections();
        const auto sourceRecord = juce::JSON::toString(graph.session()["lanes"][0]["slots"][0]);
        juce::String id; const auto copied = graph.duplicateSlot(0, 0, -1, library, &id);
        check("single-machine copy freezes legacy wires and leaves independent MASTER copy unplugged", copied.isEmpty()
            && graph.hasExplicitRouting() && graph.routingConnections() == wires && graph.lanes[0]->slots[0].get() == original
            && graph.master.slots.size() == 1 && id.isNotEmpty() && id != original->instanceId && graph.master.slots[0]->instanceId == id
            && graph.master.slots[0]->processor.get() != original->processor.get());
        if (copied.isEmpty() && graph.master.slots.size() == 1)
        {
            const auto copyRecord = graph.session()["master"]["slots"][0];
            check("single-machine copy preserves nondefault state trim bypass and unknown records", near(graph.master.slots[0]->processor->getParameters()[0]->getValue(), .25f)
                && graph.master.slots[0]->nodeGainDb == -7.5f && graph.master.slots[0]->bypass
                && copyRecord["futureCopy"].toString() == "retained slot extension"
                && copyRecord["identity"]["futureIdentity"].toString() == "retained identity extension"
                && copyRecord["locator"]["futureLocator"].toString() == "retained locator extension"
                && sourceRecord == juce::JSON::toString(graph.session()["lanes"][0]["slots"][0]));
            graph.master.slots[0]->processor->getParameters()[0]->setValueNotifyingHost(.75f);
            check("editing copied machine parameter leaves original processor state independent", near(parameter->getValue(), .25f)
                && near(graph.master.slots[0]->processor->getParameters()[0]->getValue(), .75f));
            juce::String nextId;
            check("MASTER machine copy appends one independently identified lane machine without any cables", graph.duplicateSlot(-1, 0, 0, library, &nextId).isEmpty()
                && graph.lanes[0]->slots.size() == 2 && nextId != id && graph.routingConnections() == wires
                && near(graph.lanes[0]->slots[1]->processor->getParameters()[0]->getValue(), .75f));
        }
        const auto before = juce::JSON::toString(graph.session()); juce::String untouched = "unwritten output";
        check("invalid single-machine copy targets retain exact document and output ID", graph.duplicateSlot(-2,0,0,library,&untouched).isNotEmpty()
            && graph.duplicateSlot(0,99,0,library,&untouched).isNotEmpty()
            && graph.duplicateSlot(0,0,machineStorage::unavailable,library,&untouched).isNotEmpty()
            && untouched == "unwritten output" && before == juce::JSON::toString(graph.session()));
        original->nodeGainDb = std::numeric_limits<float>::quiet_NaN();
        const auto malformed = graph.duplicateSlot(0,0,0,library,&untouched); original->nodeGainDb = -7.5f;
        check("malformed source control state refuses copy without adopting or writing output ID", malformed.contains("Invalid machine gain")
            && before == juce::JSON::toString(graph.session()) && untouched == "unwritten output");
        graph.running = true; const auto active = graph.duplicateSlot(0,0,0,library); graph.running = false;
        const auto prepared = graph.prepare(48000,256); const auto held = graph.duplicateSlot(0,0,0,library); graph.stop();
        check("active or prepared machine copy refuses before any adoption", active.isNotEmpty() && prepared.isEmpty() && held.isNotEmpty()
            && before == juce::JSON::toString(graph.session()));
        while (graph.master.slots.size() < size_t(ProcessGraph::maxSlots)) graph.master.slots.push_back(library.builtin("Trim"));
        const auto full = juce::JSON::toString(graph.session());
        check("single-machine copy capacity refusal preserves entire graph and original processor", graph.duplicateSlot(0,0,-1,library).isNotEmpty()
            && full == juce::JSON::toString(graph.session()) && graph.lanes[0]->slots[0].get() == original);
        original->processor.reset(); const auto missing = juce::JSON::toString(graph.session());
        check("missing source is retained rather than duplicated as a failed machine", graph.duplicateSlot(0,0,0,library).contains("missing")
            && missing == juce::JSON::toString(graph.session()) && graph.lanes[0]->slots[0].get() == original);
    }
    {
        IrAsset asset; asset.sourceRate = 48000; asset.metadata = {"copy fixture", "embedded only", "synthetic"};
        for (auto& path : asset.matrix) path.resize(17);
        asset.matrix[0][0] = .7f; asset.matrix[1][2] = .13f; asset.matrix[2][3] = -.11f; asset.matrix[3][1] = .55f;
        ProcessGraph graph; auto slot = library.builtin("matrix-ir");
        auto* original = dynamic_cast<MatrixIrProcessor*>(slot->processor.get()); std::string diagnostic;
        const bool configured = original->setOriginalAsset(asset, diagnostic) && original->setParameterPlain("mix", 35);
        graph.lanes[0]->slots.push_back(std::move(slot));
        const auto source = graph.session()["lanes"][0]["slots"][0]["state"].toString();
        const auto copied = graph.duplicateSlot(0,0,0,library);
        check("embedded Matrix IR single-machine copy restores original AIR bytes and nondefault mix", configured && copied.isEmpty()
            && graph.lanes[0]->slots.size() == 2 && graph.session()["lanes"][0]["slots"][1]["state"].toString() == source);
        if (copied.isEmpty() && graph.lanes[0]->slots.size() == 2)
        {
            auto* copy = dynamic_cast<MatrixIrProcessor*>(graph.lanes[0]->slots[1]->processor.get());
            asset.matrix[0][0] = .2f;
            check("copied IR assets and Mix are independent of their source", copy && copy != original && copy->wetMixPercent() == 35
                && copy->originalAsset().matrix[0].data() != original->originalAsset().matrix[0].data()
                && copy->setOriginalAsset(asset, diagnostic) && copy->setParameterPlain("mix", 80)
                && original->wetMixPercent() == 35 && original->originalAsset().matrix[0][0] == .7f
                && graph.session()["lanes"][0]["slots"][0]["state"].toString() == source);
        }
        ProcessGraph unconfigured; unconfigured.lanes[0]->slots.push_back(library.builtin("matrix-ir"));
        const auto* pointer = unconfigured.lanes[0]->slots[0].get(); const auto wires = unconfigured.routingConnections(); juce::String id = "unchanged";
        check("failed fresh IR state capture preserves original implicit graph and output ID", unconfigured.duplicateSlot(0,0,0,library,&id).contains("state capture failed")
            && !unconfigured.hasExplicitRouting() && unconfigured.routingConnections() == wires
            && unconfigured.lanes[0]->slots.size() == 1 && unconfigured.lanes[0]->slots[0].get() == pointer && id == "unchanged");
    }
    {
        IrAsset asset; asset.sourceRate = 48000;
        for (auto& path : asset.matrix) path.resize(MatrixConvolver::maxIrSamples);
        asset.matrix[0][0] = .7f; asset.matrix[3][0] = .55f;
        ProcessGraph graph; auto slot = library.builtin("matrix-ir"); std::string diagnostic;
        const bool configured = dynamic_cast<MatrixIrProcessor*>(slot->processor.get())->setOriginalAsset(asset, diagnostic);
        graph.lanes[0]->slots.push_back(std::move(slot)); const auto* original = graph.lanes[0]->slots[0].get();
        bool eleven = configured;
        for (int n = 1; n < 11 && eleven; ++n) eleven = graph.duplicateSlot(0,0,n < 8 ? 0 : -1,library).isEmpty();
        const auto before = juce::JSON::toString(graph.session());
        check("eleven maximum embedded IR machines remain inside complete 32 MiB session budget", eleven
            && graph.lanes[0]->slots.size() == 8 && graph.master.slots.size() == 3 && before.getNumBytesAsUTF8() < 32 * 1024 * 1024);
        check("twelfth embedded IR copy is refused atomically by full session budget despite free destination slots", graph.duplicateSlot(0,0,-1,library).contains("32 MiB")
            && before == juce::JSON::toString(graph.session()) && graph.master.slots.size() == 3 && graph.lanes[0]->slots[0].get() == original);
    }
    for (double hz : {44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0})
    {
        ProcessGraph graph; graph.protection = false;
        bool unchanged = graph.prepare(hz, 256).isEmpty();
        juce::AudioBuffer<float> input(2, 257), output(2, 257);
        for (int i = 0; i < 257; ++i)
        {
            input.setSample(0, i, std::ldexp(float(i + 1), -15));
            input.setSample(1, i, -std::ldexp(float(257 - i), -17));
        }
        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 257);
        for (int ch = 0; ch < 2; ++ch)
            unchanged &= std::memcmp(input.getReadPointer(ch), output.getReadPointer(ch), 257 * sizeof(float)) == 0;
        check("single neutral bus preserves exact float PCM at " + juce::String(hz, 0) + " Hz", unchanged);
        graph.stop();
    }
    // The host must select the processor's PCM at fully wet, not reconstruct
    // it by subtracting the unrelated dry signal. In particular 1 + (2^-30-1)
    // rounds to zero in float although the plugin returned a normal value.
    for (double hz : {44100., 48000., 88200., 96000., 176400., 192000., 352800., 384000.})
        for (bool onMaster : {false, true})
            for (int latency : {0, 37})
                for (bool alias : {false, true})
                {
                    auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
                    auto slot = std::make_unique<Slot>();
                    const auto quiet = std::ldexp(1.0f, -30);
                    slot->processor = std::make_unique<FixedDelay>(latency, quiet);
                    (onMaster ? graph->master : *graph->lanes[0]).slots.push_back(std::move(slot));
                    bool exact = graph->prepare(hz, 256).isEmpty() && graph->pdcLatency == latency;
                    juce::AudioBuffer<float> input(2, ProcessGraph::maxFrames), output(2, ProcessGraph::maxFrames);
                    int position = 0;
                    for (int n : {1, 17, 257, ProcessGraph::maxFrames})
                    {
                        for (int i = 0; i < n; ++i) { input.setSample(0, i, 1); input.setSample(1, i, -.5f); }
                        auto& destination = alias ? input : output;
                        graph->process(input.getArrayOfReadPointers(), 2, destination.getArrayOfWritePointers(), 2, n);
                        for (int i = 0; i < n; ++i, ++position)
                            exact &= destination.getSample(0, i) == (position < latency ? 0 : quiet)
                                && destination.getSample(1, i) == (position < latency ? 0 : -.5f * quiet);
                    }
                    check("slot blend preserves tiny wet PCM " + juce::String(hz, 0)
                        + (onMaster ? " MASTER" : " branch") + "/PDC" + juce::String(latency)
                        + (alias ? "/in-place" : "/separate"), exact && graph->nonFiniteSamples.load() == 0);
                    graph->stop();
                }
    // A real existing Trim provider, compared with that provider called
    // directly: its float output must survive the ordinary fully-wet host.
    for (bool onMaster : {false, true})
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        auto hosted = library.builtin("Trim"), direct = library.builtin("Trim");
        hosted->processor->getParameters()[0]->setValueNotifyingHost(0);
        direct->processor->getParameters()[0]->setValueNotifyingHost(0);
        (onMaster ? graph->master : *graph->lanes[0]).slots.push_back(std::move(hosted));
        bool exact = graph->prepare(48000, 256).isEmpty();
        direct->processor->prepareToPlay(48000, 256);
        juce::AudioBuffer<float> input(2, 256), expected(2, 256), output(2, 256);
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < 256; ++i) input.setSample(ch, i, float(.1 + .002 * i) * (ch ? -.5f : 1));
        expected.makeCopyOf(input); juce::MidiBuffer events;
        direct->processor->processBlock(expected, events);
        graph->process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        for (int ch = 0; ch < 2; ++ch)
            exact &= std::memcmp(expected.getReadPointer(ch), output.getReadPointer(ch), 256 * sizeof(float)) == 0;
        check(juce::String("slot blend preserves direct Trim PCM at -60 dB / ") + (onMaster ? "MASTER" : "branch"), exact);
        direct->processor->releaseResources(); graph->stop();
    }
    // Convex interpolation of two finite float endpoints must stay finite.
    // This is offline, with protection deliberately off; no physical signal
    // is generated. A phase-inverting processor gives an independent analytic
    // trajectory MAX*(1-2*mix), avoiding the producer's two-product formula.
    for (bool onMaster : {false, true})
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
        auto slot = std::make_unique<Slot>(); slot->bypass = true;
        slot->processor = std::make_unique<FixedDelay>(0, -1.0f);
        auto* machine = slot.get();
        (onMaster ? graph->master : *graph->lanes[0]).slots.push_back(std::move(slot));
        bool ready = graph->prepare(48000, 256).isEmpty(), dryExact = ready, wetExact = ready, transitions = ready;
        juce::AudioBuffer<float> input(2, 1), output(2, 1);
        const float maximum = std::numeric_limits<float>::max();
        auto frame = [&]
        {
            input.setSample(0, 0, maximum); input.setSample(1, 0, -maximum);
            graph->process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 1);
        };
        frame(); dryExact &= output.getSample(0, 0) == maximum && output.getSample(1, 0) == -maximum;
        for (bool bypass : {false, true})
        {
            machine->bypass = bypass;
            for (int i = 0; i < 962; ++i)
            {
                frame();
                const long double mix = machine->wetMix.getCurrentValue();
                const float expected = float((1.L - 2.L * mix) * static_cast<long double>(maximum));
                transitions &= std::isfinite(output.getSample(0, 0)) && std::isfinite(output.getSample(1, 0))
                    && output.getSample(0, 0) == expected && output.getSample(1, 0) == -expected;
                if (i == 959) transitions &= mix == (bypass ? 0.L : 1.L);
            }
            if (!bypass) wetExact &= output.getSample(0, 0) == -maximum && output.getSample(1, 0) == maximum;
            else dryExact &= output.getSample(0, 0) == maximum && output.getSample(1, 0) == -maximum;
        }
        const auto suffix = onMaster ? " / MASTER" : " / branch";
        check("slot blend preserves finite dry endpoint" + juce::String(suffix), dryExact);
        check("slot blend preserves finite wet endpoint" + juce::String(suffix), wetExact);
        check("slot blend finite opposed endpoints follow both 20ms transitions" + juce::String(suffix), transitions);
        check("slot blend finite endpoints do not create nonfinite faults" + juce::String(suffix), graph->nonFiniteSamples.load() == 0);
        graph->stop();
    }
    // Known exactly representable branch contributions, independent of the
    // graph's summing buffers. Float sequential summing loses the quiet branch
    // between a large positive/negative pair before their cancellation.
    for (double hz : {44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0})
        for (bool pairFirst : {false, true})
        {
            ProcessGraph graph; graph.protection = false;
            const float quiet = std::ldexp(1.0f, -20);
            const std::array<float, 8> levels = pairFirst
                ? std::array<float, 8>{64, -64, quiet, .5f, -.5f, .25f, -.25f, 0}
                : std::array<float, 8>{64, quiet, -64, .5f, -.5f, .25f, -.25f, 0};
            for (size_t lane = 0; lane < levels.size(); ++lane)
            {
                if (lane) graph.addLane();
                graph.lanes[lane]->mute = false;
                auto slot = std::make_unique<Slot>();
                slot->processor = std::make_unique<FixedDelay>(0, levels[lane]);
                graph.lanes[lane]->slots.push_back(std::move(slot));
            }
            bool valid = graph.prepare(hz, 256).isEmpty();
            juce::AudioBuffer<float> input(2, ProcessGraph::maxFrames), output(2, ProcessGraph::maxFrames);
            for (int n : {1, 17, 257, ProcessGraph::maxFrames})
            {
                for (int i = 0; i < n; ++i) { input.setSample(0, i, 1); input.setSample(1, i, -.5f); }
                graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, n);
                for (int i = 0; i < n; ++i)
                    valid &= output.getSample(0, i) == quiet && output.getSample(1, i) == -.5f * quiet;
            }
            check("parallel cancellation retains exact quiet stereo branch at " + juce::String(hz, 0)
                + (pairFirst ? " Hz / cancelling pair first" : " Hz / quiet branch between pair"), valid);
            graph.stop();
        }
    for (const auto* id : {"parametric-eq", "parametric-eq-linear"})
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin(id));
        auto* eq = dynamic_cast<ParametricEqProcessor*>(graph.lanes[0]->slots[0]->processor.get());
        eq->setParameterPlain("band3Gain", -6); juce::String error; const auto valid = graph.session(&error);
        check(juce::String(id) + " registers strict ordinary builtin state", error.isEmpty() && valid.isObject());
        for (int variant = 0; variant < 4; ++variant)
        {
            auto damaged = valid.clone(); auto* record = damaged["lanes"][0]["slots"][0].getDynamicObject();
            juce::MemoryBlock payload; payload.fromBase64Encoding(record->getProperty("state").toString());
            if (variant == 0) payload.reset();
            if (variant == 1) static_cast<char*>(payload.getData())[3] = '2';
            if (variant == 2) payload.setSize(payload.getSize() - 1);
            if (variant == 3) record->getProperty("identity").getDynamicObject()->setProperty("builtinVersion", 2);
            if (variant != 3) record->setProperty("state", payload.toBase64Encoding());
            ProcessGraph restored;
            const bool retained = restored.loadSession(damaged, library).isEmpty() && restored.hasMissing()
                && restored.lanes[0]->slots[0]->missingState == payload && restored.prepare(48000, 256).isNotEmpty();
            check(juce::String(id) + " bad or future EQ state stays missing rather than neutral fallback " + juce::String(variant), retained);
        }
    }
    // Independent constant/pulse source, variable callback lengths, and known
    // full-chain gains. No graph delay/scratch buffer supplies the RMS oracle.
    const auto feedMatch = [](ProcessGraph& graph, int frames, float left, float right, bool pulses = false)
    {
        juce::AudioBuffer<float> buffer(2, ProcessGraph::maxFrames);
        const std::array<int, 5> pattern{1, 17, 255, 513, 2047};
        int offset = 0, iteration = 0;
        std::array<float, 2> endpoint{};
        while (offset < frames)
        {
            const int count = std::min(pattern[size_t(iteration++ % int(pattern.size()))], frames - offset);
            for (int i = 0; i < count; ++i)
            {
                buffer.setSample(0, i, pulses && (offset + i) % 16 != 0 ? 0 : left);
                buffer.setSample(1, i, pulses && (offset + i) % 16 != 0 ? 0 : right);
            }
            graph.process(buffer.getArrayOfReadPointers(), 2, buffer.getArrayOfWritePointers(), 2, count);
            endpoint = {buffer.getSample(0, count - 1), buffer.getSample(1, count - 1)};
            offset += count;
        }
        return endpoint;
    };
    const auto captureMatch = [&](ProcessGraph& graph, float left, float right, bool pulses = false)
    {
        graph.running = true;
        if (!graph.requestRmsMatch()) return false;
        feedMatch(graph, int(std::ceil(graph.rate * .5) + graph.preparedInputHistory().warmupCoverageSamples
                             + std::round(graph.rate)), left, right, pulses);
        return graph.rmsMatchState() == ProcessGraph::RmsMatchState::completed;
    };
    for (int variant = 0; variant < 4; ++variant)
    {
        auto graph = std::make_unique<ProcessGraph>();
        graph->lanes[0]->slots.push_back(library.builtin("Trim")); graph->master.slots.push_back(library.builtin("Trim"));
        bool invalidated = graph->prepare(8000, 256).isEmpty() && captureMatch(*graph, .1f, .2f) && graph->applyRmsMatch();
        if (variant < 2)
        {
            invalidated &= graph->setHostMix(variant ? -1 : 0, 0, .25f)
                && graph->setHostMix(variant ? -1 : 0, 0, 1); // ABA must invalidate even between callbacks.
        }
        else if (variant == 2) graph->lanes[0]->slots[0]->hostMix = .5f;
        else graph->master.slots[0]->hostMix = .5f;
        feedMatch(*graph, 256, .1f, .2f); ProcessGraph::RmsMatch result;
        invalidated &= graph->readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed
            && !graph->applyRmsMatch() && graph->rmsMatchWetTrimDb() == 0 && graph->rmsMatchReferenceTrimDb() == 0;
        check("HOST MIX edits invalidate captured match including ABA and direct owners " + juce::String(variant), invalidated);
        graph->stop();
    }
    // Real endpoint trims must follow explicit cables, not the lane container
    // holding a processor. The independent oracle includes both fanout paths
    // and their unequal delays; the bypassed fixture still has a node trim.
    for (double hz : {8000.0, 48000.0}) for (bool bypassed : {false, true})
    {
        ProcessGraph graph; graph.protection = false; graph.addLane();
        auto makeDelay = [](int frames, float gain)
        { auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<FixedDelay>(frames, gain); return slot; };
        graph.lanes[0]->slots.push_back(makeDelay(7, bypassed ? 3.0f : 1.0f));
        graph.lanes[1]->slots.push_back(makeDelay(13, 1.0f));
        graph.master.slots.push_back(makeDelay(3, 1.0f));
        auto& a = *graph.lanes[0]->slots[0]; auto& b = *graph.lanes[1]->slots[0]; auto& c = *graph.master.slots[0];
        a.bypass = bypassed;
        graph.lanes[0]->gainDb = -60; graph.lanes[0]->mute = true;
        graph.lanes[1]->gainDb = 18; graph.lanes[1]->pan = 1; graph.lanes[1]->mute = true;
        std::vector<ProcessGraph::RouteConnection> cables;
        for (int ch = 0; ch < 2; ++ch)
        {
            cables.push_back({"INPUT", ch, a.instanceId, ch, 0});
            cables.push_back({a.instanceId, ch, b.instanceId, ch, 0});
            cables.push_back({a.instanceId, ch, "MIX", ch, 0});
            cables.push_back({b.instanceId, ch, "MIX", ch, 1});
            cables.push_back({"MIX", ch, c.instanceId, ch, 0});
            cables.push_back({c.instanceId, ch, "OUTPUT", ch, 0});
        }
        bool ready = graph.setRoutingConnections(cables).isEmpty() && graph.setSourceGainDb(-6.020599913f)
            && graph.setNodeGainDb(0, 0, -6.020599913f) && graph.setNodeGainDb(1, 0, 6.020599913f)
            && graph.setNodeGainDb(-1, 0, -6.020599913f) && graph.prepare(hz, 256).isEmpty();
        const auto label = juce::String(hz, 0) + (bypassed ? " bypassed" : " wet");
        check("endpoint trims retain independent fanout PDC " + label, ready && graph.pdcLatency == 23);
        if (!ready) { graph.stop(); continue; }
        const double sourceGain = std::pow(10.0, double(graph.sourceGainDb.load()) / 20.0);
        const double aGain = std::pow(10.0, double(a.nodeGainDb.load()) / 20.0);
        const double bGain = std::pow(10.0, double(b.nodeGainDb.load()) / 20.0);
        const double cGain = std::pow(10.0, double(c.nodeGainDb.load()) / 20.0);
        const double coefficient = sourceGain * aGain * (1.0 + bGain) * cGain;
        auto signal = [](int frame, int ch)
        { return frame < 0 ? 0.0f : (ch ? -.12f : .2f) * std::sin(float(frame + 1) * .071f); };
        juce::AudioBuffer<float> input(2, 1024), output(2, 1024);
        const std::array<int, 5> pattern{1, 17, 255, 513, 1024};
        int offset = 0, iteration = 0, nonzero = 0; bool pcm = true, peaks = true;
        while (offset < 4096)
        {
            const int count = std::min(pattern[size_t(iteration++ % pattern.size())], 4096 - offset);
            for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < count; ++i) input.setSample(ch, i, signal(offset + i, ch));
            // Alternate genuinely aliased and separate output storage.
            auto& rendered = iteration % 2 ? input : output;
            graph.process(input.getArrayOfReadPointers(), 2, rendered.getArrayOfWritePointers(), 2, count);
            double rawPeak = 0, sourcePeak = 0, aPeak = 0, bPeak = 0, cPeak = 0;
            for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < count; ++i)
            {
                const int frame = offset + i;
                const auto expected = coefficient * signal(frame - 23, ch);
                pcm &= std::abs(double(rendered.getSample(ch, i)) - expected) < 0.00002;
                if (std::abs(rendered.getSample(ch, i)) > .001f) ++nonzero;
                rawPeak = std::max(rawPeak, std::abs(double(signal(frame, ch))));
                sourcePeak = std::max(sourcePeak, sourceGain * std::abs(double(signal(frame, ch))));
                aPeak = std::max(aPeak, sourceGain * aGain * std::abs(double(signal(frame - 7, ch))));
                bPeak = std::max(bPeak, sourceGain * aGain * bGain * std::abs(double(signal(frame - 20, ch))));
                cPeak = std::max(cPeak, std::abs(expected));
            }
            peaks &= near(graph.inputPeak, float(rawPeak)) && near(graph.sourcePeak, float(sourcePeak))
                && near(a.nodePeak, float(aPeak)) && near(b.nodePeak, float(bPeak)) && near(c.nodePeak, float(cPeak));
            offset += count;
        }
        check("endpoint trim PCM follows fanout despite muted storage lanes " + label, pcm && nonzero > 1000);
        check("endpoint peaks measure actual post-trim node signals " + label, peaks);
        graph.stop();
        check("stop clears endpoint meters " + label, graph.sourcePeak == 0 && a.nodePeak == 0 && b.nodePeak == 0 && c.nodePeak == 0);
    }
    {
        ProcessGraph graph; graph.protection = false;
        auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<FixedDelay>(9, 3.0f);
        graph.lanes[0]->slots.push_back(std::move(slot));
        graph.master.gainDb = -6.020599913f;
        bool ready = graph.setSourceGainDb(-6.020599913f) && graph.setNodeGainDb(0, 0, 6.020599913f)
            && graph.prepare(48000, 256).isEmpty();
        auto processed = feedMatch(graph, 1024, .2f, -.1f);
        check("source/node trim actually changes processed PCM without changing PDC", ready && graph.pdcLatency == 9
            && near(processed[0], .3f) && near(processed[1], -.15f));
        graph.referenceInput = true; const auto reference = feedMatch(graph, 1024, .2f, -.1f);
        check("original reference bypasses source/node trims but retains MASTER", ready
            && near(reference[0], .1f) && near(reference[1], -.05f));
        check("reference keeps trimmed graph meters advancing and raw input independent", ready
            && near(graph.inputPeak, .2f) && near(graph.sourcePeak, .1f) && near(graph.lanes[0]->slots[0]->nodePeak, .6f));
        graph.stop();
    }
    {
        ProcessGraph graph; graph.protection = false;
        auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<FixedDelay>(0);
        graph.lanes[0]->slots.push_back(std::move(slot));
        bool correct = graph.prepare(8000, 256).isEmpty() && graph.setSourceGainDb(-6.020599913f)
            && graph.setNodeGainDb(0, 0, -6.020599913f);
        const double target = std::pow(10.0, double(graph.sourceGainDb.load()) / 20.0);
        juce::AudioBuffer<float> buffer(2, 257); int offset = 0;
        for (int count : {1, 17, 139, 257})
        {
            for (int ch = 0; ch < 2; ++ch) juce::FloatVectorOperations::fill(buffer.getWritePointer(ch), ch ? -.1f : .2f, count);
            graph.process(buffer.getArrayOfReadPointers(), 2, buffer.getArrayOfWritePointers(), 2, count);
            for (int i = 0; i < count; ++i)
            {
                const double gain = 1.0 + (target - 1.0) * std::min(1.0, double(offset + i + 1) / 160.0);
                for (int ch = 0; ch < 2; ++ch)
                    correct &= std::abs(double(buffer.getSample(ch, i)) - (ch ? -.1 : .2) * gain * gain) < 0.00002;
            }
            offset += count;
        }
        check("source and node use independent 20ms stereo ramps across callback splits", correct);
        graph.setSourceGainDb(0); graph.setNodeGainDb(0, 0, 0); feedMatch(graph, 256, .2f, -.1f);
        juce::AudioBuffer<float> input(2, 257);
        for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 257; ++i)
            input.setSample(ch, i, std::ldexp(float((ch ? -1 : 1) * (i + 1)), -13));
        graph.process(input.getArrayOfReadPointers(), 2, buffer.getArrayOfWritePointers(), 2, 257);
        bool neutral = true;
        for (int ch = 0; ch < 2; ++ch) neutral &= std::memcmp(input.getReadPointer(ch), buffer.getReadPointer(ch), 257 * sizeof(float)) == 0;
        check("returning both endpoint trims to zero restores exact neutral PCM", neutral);
        const auto nan = std::numeric_limits<float>::quiet_NaN();
        check("endpoint setters reject invalid gains and slot coordinates without edits", !graph.setSourceGainDb(nan)
            && !graph.setSourceGainDb(-60.1f) && !graph.setNodeGainDb(0, 0, 18.1f) && !graph.setNodeGainDb(-2, 0, 1)
            && !graph.setNodeGainDb(0, 1, 1) && graph.sourceGainDb == 0 && graph.lanes[0]->slots[0]->nodeGainDb == 0);
        graph.stop();
    }
    for (int variant = 0; variant < 4; ++variant)
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        bool correct = graph.prepare(8000, 256).isEmpty() && captureMatch(graph, .1f, .2f) && graph.applyRmsMatch();
        if (variant == 0) { graph.setSourceGainDb(-3); graph.setSourceGainDb(0); } // ABA between callbacks.
        if (variant == 1) { graph.setNodeGainDb(0, 0, -3); graph.setNodeGainDb(0, 0, 0); }
        if (variant == 2) graph.sourceGainDb = -3; // Existing direct-atomic owners.
        if (variant == 3) graph.lanes[0]->slots[0]->nodeGainDb = -3;
        feedMatch(graph, 256, .1f, .2f); ProcessGraph::RmsMatch result;
        correct &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed
            && !graph.applyRmsMatch() && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0;
        check("endpoint controls invalidate RMS measurement/applied trim " + juce::String(variant), correct);
        graph.stop();
    }
    {
        ProcessGraph source; source.lanes[0]->slots.push_back(library.builtin("Trim"));
        source.master.slots.push_back(library.builtin("Trim"));
        source.setSourceGainDb(-12); source.setNodeGainDb(0, 0, -9); source.setNodeGainDb(-1, 0, 3.25f);
        auto document = source.session();
        auto extension = juce::JSON::parse("{\"nested\":[17,true,\"kept\"]}");
        document["sourceControls"].getDynamicObject()->setProperty("futureInput", extension.clone());
        document["lanes"][0]["slots"][0].getDynamicObject()->setProperty("futureNode", extension.clone());
        ProcessGraph restored;
        bool loaded = restored.loadSession(document, library).isEmpty(); const auto roundTrip = restored.session();
        check("endpoint gains round trip on INPUT/lane/master nodes with unknown metadata retained", loaded
            && restored.sourceGainDb == -12 && restored.lanes[0]->slots[0]->nodeGainDb == -9
            && restored.master.slots[0]->nodeGainDb == 3.25f
            && juce::JSON::toString(roundTrip["sourceControls"]["futureInput"]) == juce::JSON::toString(extension)
            && juce::JSON::toString(roundTrip["lanes"][0]["slots"][0]["futureNode"]) == juce::JSON::toString(extension));
        check("runtime endpoint meters are excluded from generated sessions", roundTrip["sourceControls"]["sourcePeak"].isVoid()
            && roundTrip["lanes"][0]["slots"][0]["nodePeak"].isVoid());
        auto legacy = document.clone(); legacy.getDynamicObject()->removeProperty("sourceControls");
        legacy["lanes"][0]["slots"][0].getDynamicObject()->removeProperty("nodeGainDb");
        legacy["master"]["slots"][0].getDynamicObject()->removeProperty("nodeGainDb");
        loaded = restored.loadSession(legacy, library).isEmpty();
        check("legacy missing endpoint gain fields reset INPUT and all node trims to zero", loaded
            && restored.sourceGainDb == 0 && restored.lanes[0]->slots[0]->nodeGainDb == 0 && restored.master.slots[0]->nodeGainDb == 0);
        auto missingInputGain = document.clone(); missingInputGain["sourceControls"].getDynamicObject()->removeProperty("gainDb");
        check("unknown INPUT envelope survives with absent gain defaulting to zero", restored.loadSession(missingInputGain, library).isEmpty()
            && restored.sourceGainDb == 0 && !restored.session()["sourceControls"]["futureInput"].isVoid());
        const auto before = juce::JSON::toString(restored.session());
        for (int variant = 0; variant < 8; ++variant)
        {
            auto invalid = document.clone();
            if (variant == 0) invalid.getDynamicObject()->setProperty("sourceControls", true);
            if (variant == 1) invalid["sourceControls"].getDynamicObject()->setProperty("gainDb", "-3");
            if (variant == 2) invalid["sourceControls"].getDynamicObject()->setProperty("gainDb", -60.1);
            if (variant == 3) invalid["sourceControls"].getDynamicObject()->setProperty("gainDb", std::numeric_limits<double>::quiet_NaN());
            if (variant == 4) invalid["lanes"][0]["slots"][0].getDynamicObject()->setProperty("nodeGainDb", true);
            if (variant == 5) invalid["lanes"][0]["slots"][0].getDynamicObject()->setProperty("nodeGainDb", 18.1);
            if (variant == 6) invalid["master"]["slots"][0].getDynamicObject()->setProperty("nodeGainDb", std::numeric_limits<double>::infinity());
            if (variant == 7) invalid["lanes"][0]["slots"][0].getDynamicObject()->setProperty("nodeGainDb", juce::var());
            check("invalid optional endpoint gain rejects before adoption " + juce::String(variant), restored.loadSession(invalid, library).isNotEmpty()
                && juce::JSON::toString(restored.session()) == before);
        }
        check("endpoint gain range accepts exact safe boundaries", restored.setSourceGainDb(-60) && restored.setNodeGainDb(0, 0, 18)
            && restored.loadSession(restored.session(), library).isEmpty() && restored.sourceGainDb == -60 && restored.lanes[0]->slots[0]->nodeGainDb == 18);
        restored.sourceGainDb = std::numeric_limits<float>::infinity(); juce::String error;
        check("invalid direct INPUT atomic cannot be serialized or prepared", restored.session(&error).isVoid()
            && error.isNotEmpty() && restored.prepare(48000, 256).isNotEmpty());
        restored.sourceGainDb = 0; restored.lanes[0]->slots[0]->nodeGainDb = std::numeric_limits<float>::quiet_NaN();
        check("invalid direct node atomic cannot be serialized or prepared", restored.session(&error).isVoid()
            && error.isNotEmpty() && restored.prepare(48000, 256).isNotEmpty());
        restored.stop();
    }
    for (float effectDb : {-6.0f, 6.0f})
    {
        ProcessGraph graph;
        const float effectGain = juce::Decibels::decibelsToGain(effectDb);
        auto laneInsert = std::make_unique<Slot>(), masterInsert = std::make_unique<Slot>();
        laneInsert->processor = std::make_unique<FixedDelay>(19, effectGain);
        masterInsert->processor = std::make_unique<FixedDelay>(11, 1.0f);
        graph.lanes[0]->slots.push_back(std::move(laneInsert)); graph.master.slots.push_back(std::move(masterInsert));
        graph.master.gainDb = -3;
        bool passed = graph.prepare(8000, 256).isEmpty() && !graph.requestRmsMatch()
            && captureMatch(graph, .12f, -.08f);
        ProcessGraph::RmsMatch result;
        const double masterGain = std::pow(10.0, -3.0 / 20.0);
        const double expectedReference = std::sqrt((.12 * .12 + .08 * .08) / 2.0) * masterGain;
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::none
            && result.measuredFrames == 8000 && result.settleFrames == 4030 && !result.finiteHistory
            && std::abs(result.referenceRms - expectedReference) < 1e-7
            && std::abs(result.wetRms - expectedReference * effectGain) < 1e-7
            && std::abs(result.differenceDb - effectDb) < 1e-5
            && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0;
        const auto before = feedMatch(graph, 256, .12f, -.08f);
        passed &= near(before[0], .12f * effectGain * float(masterGain)) && graph.applyRmsMatch();
        const float quieterGain = std::min(1.0f, effectGain);
        const auto wet = feedMatch(graph, 256, .12f, -.08f);
        graph.referenceInput = true;
        const auto reference = feedMatch(graph, 256, .12f, -.08f);
        passed &= near(wet[0], .12f * quieterGain * float(masterGain)) && near(reference[0], wet[0])
            && near(reference[1], wet[1])
            && near(graph.rmsMatchWetTrimDb(), -std::max(effectDb, 0.0f))
            && near(graph.rmsMatchReferenceTrimDb(), std::min(effectDb, 0.0f));
        // Capture still sees untrimmed branches after Apply; re-measure never
        // compounds the existing match or changes audition by itself.
        passed &= captureMatch(graph, .12f, -.08f) && graph.readRmsMatch(result)
            && result.issue == ProcessGraph::RmsMatchIssue::none && std::abs(result.differenceDb - effectDb) < 1e-5;
        graph.referenceInput = effectDb < 0;
        feedMatch(graph, 256, .12f, -.08f);
        graph.running = false; const auto matchedSession = graph.session(); graph.running = true;
        graph.resetRmsMatch();
        const auto resetFirst = feedMatch(graph, 1, .12f, -.08f);
        const float oldTrim = effectDb < 0 ? effectGain : 1.0f / effectGain;
        const float untrimmed = .12f * float(masterGain) * (effectDb < 0 ? 1.0f : effectGain);
        passed &= near(resetFirst[0], untrimmed * (oldTrim + (1.0f - oldTrim) / 160.0f));
        feedMatch(graph, 256, .12f, -.08f);
        graph.running = false; const auto resetSession = graph.session(); graph.running = true;
        passed &= juce::JSON::toString(matchedSession) == juce::JSON::toString(resetSession)
            && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0;
        graph.noteControlChange(); graph.master.mute = true;
        graph.referenceInput = true; const auto mutedReference = feedMatch(graph, 256, .12f, -.08f);
        graph.referenceInput = false; const auto mutedWet = feedMatch(graph, 256, .12f, -.08f);
        passed &= mutedReference[0] == 0 && mutedReference[1] == 0 && mutedWet[0] == 0 && mutedWet[1] == 0;
        check("whole-chain RMS stereo math/PDC/explicit attenuation/apply-remeasure/session exclusion " + juce::String(effectDb), passed);
    }
    {
        ProcessGraph graph; graph.lanes[0]->gainDb = -6;
        bool passed = graph.prepare(8000, 256).isEmpty() && captureMatch(graph, .1f, .1f) && graph.applyRmsMatch();
        feedMatch(graph, 256, .1f, .1f);
        // A visible direct mixer change resets applied gain even without the
        // explicit host hook. ABA entirely between callbacks needs the hook.
        graph.lanes[0]->gainDb = -3;
        feedMatch(graph, 256, .1f, .1f);
        ProcessGraph::RmsMatch result;
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed
            && !graph.applyRmsMatch() && graph.rmsMatchReferenceTrimDb() == 0;
        passed &= captureMatch(graph, .1f, .1f) && graph.applyRmsMatch();
        graph.noteControlChange(); graph.lanes[0]->gainDb = 0;
        graph.noteControlChange(); graph.lanes[0]->gainDb = -3;
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph.applyRmsMatch();
        passed &= graph.requestRmsMatch(); feedMatch(graph, 17, .1f, .1f);
        graph.resetRmsMatch();
        passed &= !graph.requestRmsMatch(); feedMatch(graph, 256, .1f, .1f);
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed;
        check("RMS direct control invalidation/host ABA/busy reset ownership", passed);
    }
    {
        ProcessGraph graph; auto slot = library.builtin("Trim");
        auto* amount = dynamic_cast<Builtin*>(slot->processor.get())->amount; *amount = -6;
        graph.lanes[0]->slots.push_back(std::move(slot));
        bool passed = graph.prepare(8000, 256).isEmpty() && captureMatch(graph, .1f, .1f) && graph.applyRmsMatch();
        ProcessGraph::RmsMatch result;
        passed &= graph.readRmsMatch(result) && result.finiteHistory && result.settleFrames == 4000;
        *amount = -3; *amount = -6;
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed
            && !graph.applyRmsMatch() && graph.rmsMatchReferenceTrimDb() == 0;
        passed &= captureMatch(graph, .1f, .1f); feedMatch(graph, 80001, .1f, .1f);
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::expired && !graph.applyRmsMatch();
        graph.running = false;
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::stopped && !graph.requestRmsMatch();
        graph.stop(); passed &= graph.rmsMatchState() == ProcessGraph::RmsMatchState::inactive && !graph.requestRmsMatch();
        check("RMS observable parameter ABA/expiry/stopped lifecycle", passed);
    }
    for (int variant = 0; variant < 9; ++variant)
    {
        ProcessGraph graph;
        auto slot = std::make_unique<Slot>();
        const float effectDb = variant == 1 ? -13.0f : variant == 7 ? -12.0f : variant == 8 ? 12.0f : 0.0f;
        if (variant == 3) slot->processor = std::make_unique<MatchTestOutput>(std::numeric_limits<float>::infinity());
        else if (variant == 5) slot->processor = std::make_unique<MatchTestOutput>(.3f);
        else if (variant == 6) slot->processor = std::make_unique<MatchTestOutput>(.95f, true);
        else slot->processor = std::make_unique<FixedDelay>(0, juce::Decibels::decibelsToGain(effectDb));
        graph.lanes[0]->slots.push_back(std::move(slot));
        float level = variant == 0 ? 0 : variant == 2 ? std::numeric_limits<float>::quiet_NaN()
            : variant == 4 ? 1.1f : variant == 5 ? .95f : variant == 6 ? .3f : .01f;
        bool passed = graph.prepare(8000, 256).isEmpty() && captureMatch(graph, level, level, variant == 5);
        ProcessGraph::RmsMatch result;
        const std::array<ProcessGraph::RmsMatchIssue, 9> expected{
            ProcessGraph::RmsMatchIssue::silence, ProcessGraph::RmsMatchIssue::correctionRange,
            ProcessGraph::RmsMatchIssue::nonfinite, ProcessGraph::RmsMatchIssue::nonfinite,
            ProcessGraph::RmsMatchIssue::clipping, ProcessGraph::RmsMatchIssue::headroom,
            ProcessGraph::RmsMatchIssue::headroom, ProcessGraph::RmsMatchIssue::none, ProcessGraph::RmsMatchIssue::none};
        passed &= graph.readRmsMatch(result) && result.issue == expected[size_t(variant)]
            && graph.applyRmsMatch() == (variant >= 7);
        if (variant >= 7) passed &= graph.rmsMatchWetTrimDb() >= -12 && graph.rmsMatchReferenceTrimDb() >= -12;
        check("RMS silence/range/nonfinite/clipping/both-branch headroom/boundary variant " + juce::String(variant), passed);
    }
    for (const bool boostInput : {false, true})
    {
        for (const bool safeOutput : {false, true})
        {
            ProcessGraph graph;
            const float boostDb = 20 * std::log10(2.0f);
            if (boostInput) graph.setSourceGainDb(boostDb);
            else
            {
                auto boost = std::make_unique<Slot>();
                boost->processor = std::make_unique<FixedDelay>(0, 2.0f);
                graph.lanes[0]->slots.push_back(std::move(boost));
            }
            auto trim = std::make_unique<Slot>();
            trim->processor = std::make_unique<FixedDelay>(0, safeOutput ? 0.4f : 1.0f);
            graph.master.slots.push_back(std::move(trim));
            bool passed = graph.prepare(8000, 256).isEmpty() && captureMatch(graph, .6f, -.5f);
            ProcessGraph::RmsMatch result;
            const auto expected = safeOutput ? ProcessGraph::RmsMatchIssue::none : ProcessGraph::RmsMatchIssue::clipping;
            passed &= graph.readRmsMatch(result) && result.issue == expected && graph.applyRmsMatch() == safeOutput;
            if (safeOutput)
                passed &= std::abs(result.differenceDb - 20 * std::log10(0.8)) < 1e-5
                    && result.referencePeak < .61 && result.wetPeak < .49;
            check(juce::String(boostInput ? "RMS INPUT float headroom" : "RMS processor float headroom")
                + (safeOutput ? " permits the safe monitor" : " still refuses an overloaded monitor"), passed);
        }
    }
    for (const bool loudness : {false, true})
    {
        using Issue = ProcessGraph::RmsMatchIssue;
        constexpr int rate = 48000, block = 256;
        const int measured = rate * (loudness ? 3 : 1);
        const auto run = [&](bool splitAtWindow, bool overloadInside)
        {
            auto graph = std::make_unique<ProcessGraph>();
            auto boost = std::make_unique<Slot>();
            boost->processor = std::make_unique<FixedDelay>(0, 2.0f);
            graph->lanes[0]->slots.push_back(std::move(boost));
            graph->master.gainDb = -18;
            if (graph->prepare(rate, block).isNotEmpty()) return false;
            graph->running = true;
            if (!(loudness ? graph->requestLoudnessMatch() : graph->requestRmsMatch())) return false;
            const int boundary = rate / 2 + int(graph->preparedInputHistory().warmupCoverageSamples) + measured;
            const int overload = boundary - (overloadInside ? 1 : 0);
            juce::AudioBuffer<float> pcm(2, block);
            const auto feed = [&](int offset, int count)
            {
                for (int i = 0; i < count; ++i)
                {
                    const int frame = offset + i;
                    const float tone = float(.1 * std::sin(2 * std::numbers::pi * 997 * double(frame) / rate));
                    pcm.setSample(0, i, tone);
                    pcm.setSample(1, i, frame == overload ? 1.25f : -.7f * tone);
                }
                graph->process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, count);
            };
            // Same samples exactly. Only the final callback boundary changes.
            const int tail = boundary - 23;
            for (int offset = 0; offset < tail;)
            {
                const int count = std::min(block, tail - offset);
                feed(offset, count);
                offset += count;
            }
            if (splitAtWindow) { feed(tail, 23); feed(boundary, 18); }
            else feed(tail, 41);
            ProcessGraph::RmsMatch match;
            if (!graph->readRmsMatch(match)) return false;
            if (overloadInside) return match.issue == Issue::clipping && !graph->applyRmsMatch();
            return match.issue == Issue::none && match.measuredFrames == uint64_t(measured)
                && std::abs(match.differenceDb - 20 * std::log10(2.0)) < 1e-5 && graph->applyRmsMatch();
        };
        const juce::String metric = loudness ? "short-term loudness" : "RMS";
        check(metric + " accepts an overload in the following callback outside the match window", run(true, false));
        check(metric + " ignores an overload after the exact window within the same callback", run(false, false));
        check(metric + " still refuses an overload on the final measured frame", run(false, true));
    }
    {
        using Metric = ProcessGraph::MatchMetric;
        using Issue = ProcessGraph::RmsMatchIssue;
        using State = ProcessGraph::RmsMatchState;
        using Pcm = std::array<std::vector<float>, 2>;
        const auto tone = [](double rate, size_t frames, bool mixture = false)
        {
            Pcm pcm{std::vector<float>(frames), std::vector<float>(frames)};
            for (size_t i = 0; i < frames; ++i)
            {
                const double phase = 2.0 * std::numbers::pi * double(i) / rate;
                // Varying envelope makes a non-aligned comparison observable.
                const double amplitude = mixture ? .1 : (i / 7013 % 3 == 0 ? .06 : .12);
                pcm[0][i] = float(amplitude * (mixture ? std::sin(100 * phase) + std::sin(8000 * phase)
                                                       : std::sin(1000 * phase)));
                pcm[1][i] = -.7f * pcm[0][i];
            }
            return pcm;
        };
        const auto render = [](ProcessGraph& graph, const Pcm& input, Pcm& output, size_t first, size_t last, bool split)
        {
            const std::array<size_t, 6> lengths{1, 17, 255, 31, 2047, 513};
            size_t packet = 0;
            while (first < last)
            {
                const int frames = int(std::min(last - first, split ? lengths[packet++ % lengths.size()] : size_t(256)));
                const float* in[]{input[0].data() + first, input[1].data() + first};
                float* out[]{output[0].data() + first, output[1].data() + first};
                graph.process(in, 2, out, 2, frames); first += size_t(frames);
            }
        };
        const auto addGain = [](ProcessGraph& graph, float gain, int delay)
        {
            auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<FixedDelay>(delay, gain);
            graph.lanes[0]->slots.push_back(std::move(slot));
        };
        for (double rate : {44100., 48000.}) for (float gainDb : {-6.f, 6.f})
        {
            ProcessGraph graph, untouched;
            const float gain = juce::Decibels::decibelsToGain(gainDb);
            addGain(graph, gain, 37); addGain(untouched, gain, 37);
            bool passed = graph.prepare(rate, 256).isEmpty() && untouched.prepare(rate, 256).isEmpty();
            const int latency = graph.pdcLatency;
            const size_t settle = size_t(std::ceil(rate * .5)) + size_t(graph.preparedInputHistory().warmupCoverageSamples);
            const size_t capture = size_t(std::round(rate * 3)), end = settle + capture;
            const auto input = tone(rate, end + 256);
            Pcm output{std::vector<float>(input[0].size()), std::vector<float>(input[0].size())}, ordinary = output;
            graph.running = untouched.running = true;
            passed &= graph.rmsMatchMetric() == Metric::rms && graph.requestLoudnessMatch()
                && graph.rmsMatchMetric() == Metric::shortTermLoudness && !graph.requestRmsMatch();
            render(graph, input, output, 0, end - 1, true);
            passed &= graph.rmsMatchState() == State::measuring && graph.rmsMatchMetric() == Metric::shortTermLoudness;
            render(graph, input, output, end - 1, end, true);
            render(untouched, input, ordinary, 0, end, true);
            ProcessGraph::RmsMatch result;
            double energy = 0, peak = 0;
            for (size_t i = settle - size_t(latency); i < end - size_t(latency); ++i)
                for (int ch = 0; ch < 2; ++ch)
                {
                    const double value = input[size_t(ch)][i]; energy += value * value; peak = std::max(peak, std::abs(value));
                }
            const double referenceRms = std::sqrt(energy / (2.0 * double(capture)));
            passed &= graph.readRmsMatch(result) && result.metric == Metric::shortTermLoudness && result.issue == Issue::none
                && result.measuredFrames == capture && result.settleFrames == settle && result.completedFrame == end
                && std::abs(result.referenceRms - referenceRms) < 1e-10
                && std::abs(result.wetRms - referenceRms * gain) < 1e-8
                && std::abs(result.referencePeak - peak) < 1e-10 && std::abs(result.wetPeak - peak * gain) < 1e-8
                && std::abs(result.differenceDb - gainDb) < 1e-5
                && std::abs(result.wetLufs - result.referenceLufs - gainDb) < 1e-5
                && graph.pdcLatency == latency && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0;
            for (int ch = 0; ch < 2; ++ch)
                passed &= std::memcmp(output[size_t(ch)].data(), ordinary[size_t(ch)].data(), end * sizeof(float)) == 0;
            passed &= graph.applyRmsMatch() && std::abs(graph.rmsMatchWetTrimDb() + std::max(0.f, gainDb)) < 1e-5
                && std::abs(graph.rmsMatchReferenceTrimDb() - std::min(0.f, gainDb)) < 1e-5;
            // A second request explicitly restores the legacy one-second path.
            passed &= graph.requestRmsMatch() && graph.rmsMatchMetric() == Metric::rms;
            graph.stop(); untouched.stop();
            passed &= graph.rmsMatchMetric() == Metric::rms && graph.rmsMatchState() == State::inactive;
            check("loudness exact 3s/aligned raw diagnostics/no PCM or PDC change/explicit apply "
                  + juce::String(rate) + " Hz " + juce::String(gainDb) + " dB", passed);
        }
        for (const auto metric : {Metric::rms, Metric::shortTermLoudness})
        {
            constexpr double rate = 48000;
            const auto measureQuiet = [&](float amplitude, bool muted)
            {
                ProcessGraph graph;
                graph.master.gainDb = -48;
                graph.master.mute = muted;
                addGain(graph, .5f, 0);
                if (graph.prepare(rate, 256).isNotEmpty()) return false;
                graph.running = true;
                if (!(metric == Metric::rms ? graph.requestRmsMatch() : graph.requestLoudnessMatch())) return false;
                const auto frames = size_t(rate * (metric == Metric::rms ? 1.5 : 3.5))
                    + size_t(graph.preparedInputHistory().warmupCoverageSamples);
                auto input = tone(rate, frames);
                for (auto& channel : input)
                    for (auto& sample : channel) sample *= amplitude / .12f;
                Pcm output{std::vector<float>(frames), std::vector<float>(frames)};
                render(graph, input, output, 0, frames, true);
                ProcessGraph::RmsMatch result;
                if (!graph.readRmsMatch(result)) return false;
                if (muted || amplitude < 1e-4f)
                    return result.issue == Issue::silence && !graph.applyRmsMatch();
                return result.issue == Issue::none && result.referenceRms < 1e-4
                    && std::abs(result.differenceDb - 20 * std::log10(.5)) < 1e-5 && graph.applyRmsMatch()
                    && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() < -6;
            };
            check(juce::String(metric == Metric::rms ? "RMS" : "short-term loudness")
                + " matches a quiet monitor without accepting a silent or muted signal",
                measureQuiet(.001f, false) && measureQuiet(.00003f, false) && measureQuiet(.001f, true));
        }
        // Published ITU 48 kHz table evaluated in the frequency domain. No
        // production K design, state recurrence or measured PCM is the oracle.
        const auto kEnergy = [](double hz)
        {
            const auto z = std::polar(1., -2 * std::numbers::pi * hz / 48000.);
            const auto shelf = (1.53512485958697 - 2.69169618940638 * z + 1.19839281085285 * z * z)
                / (1. - 1.69065929318241 * z + .73248077421585 * z * z);
            const auto rlb = (1. - 2. * z + z * z) / (1. - 1.99004745483398 * z + .99007225036621 * z * z);
            return std::norm(shelf * rlb);
        };
        ProcessGraph rmsGraph, loudGraph, partitionGraph;
        for (auto* graph : {&rmsGraph, &loudGraph, &partitionGraph})
        {
            auto slot = std::make_unique<Slot>(); slot->processor = std::make_unique<MatchTestDifference>();
            graph->lanes[0]->slots.push_back(std::move(slot)); graph->prepare(48000, 256); graph->running = true;
        }
        const size_t frames = 168000; // 0.5s warmup + exact 3s at 48 kHz.
        const auto input = tone(48000, frames, true);
        Pcm output{std::vector<float>(frames), std::vector<float>(frames)}, fixed = output;
        bool passed = rmsGraph.requestRmsMatch() && loudGraph.requestLoudnessMatch() && partitionGraph.requestLoudnessMatch();
        render(rmsGraph, input, output, 0, frames, true);
        render(loudGraph, input, output, 0, frames, true);
        render(partitionGraph, input, fixed, 0, frames, false);
        ProcessGraph::RmsMatch rms, loud, partition;
        const auto differenceEnergy = [](double hz) { return std::pow(std::sin(std::numbers::pi * hz / 48000.), 2); };
        const double expectedRms = 10 * std::log10((differenceEnergy(100) + differenceEnergy(8000)) / 2.);
        const double expectedLoud = 10 * std::log10((kEnergy(100) * differenceEnergy(100) + kEnergy(8000) * differenceEnergy(8000))
                                                   / (kEnergy(100) + kEnergy(8000)));
        const double expectedReferenceLufs = -.691 + 10 * std::log10(.1 * .1 * (1. + .7 * .7) * .5 * (kEnergy(100) + kEnergy(8000)));
        passed &= rmsGraph.readRmsMatch(rms) && loudGraph.readRmsMatch(loud) && partitionGraph.readRmsMatch(partition)
            && rms.issue == Issue::none && loud.issue == Issue::none && partition.issue == Issue::none
            && rms.metric == Metric::rms && rms.measuredFrames == 48000 && loud.measuredFrames == 144000
            && std::abs(rms.differenceDb - expectedRms) < 1e-5 && std::abs(loud.differenceDb - expectedLoud) < 1e-5
            && std::abs(loud.referenceLufs - expectedReferenceLufs) < 1e-5 && std::abs(loud.differenceDb - rms.differenceDb) > 1
            && partition.completedFrame == loud.completedFrame && partition.measuredFrames == loud.measuredFrames
            && partition.referenceLufs == loud.referenceLufs && partition.wetLufs == loud.wetLufs;
        for (int ch = 0; ch < 2; ++ch) passed &= std::memcmp(output[size_t(ch)].data(), fixed[size_t(ch)].data(), frames * sizeof(float)) == 0;
        check("loudness frequency-dependent correction departs from RMS using independent ITU response/block partition oracle", passed);
        rmsGraph.stop(); loudGraph.stop(); partitionGraph.stop();

        for (int variant = 0; variant < 8; ++variant)
        {
            ProcessGraph graph;
            addGain(graph, variant == 5 ? juce::Decibels::decibelsToGain(-13.f) : 1.f, 0);
            bool correct = graph.prepare(48000, 256).isEmpty(); graph.running = true;
            correct &= graph.requestLoudnessMatch();
            const float level = variant == 0 ? 0 : variant == 1 ? .1f : variant == 2 ? std::numeric_limits<float>::quiet_NaN()
                : variant == 3 ? std::numeric_limits<float>::infinity() : variant == 4 ? 1.1f : .1f;
            if (variant <= 4) feedMatch(graph, int(frames), level, level);
            else if (variant == 7) feedMatch(graph, int(frames), .95f, .95f, true);
            else
            {
                if (variant == 6) { graph.noteControlChange(); graph.noteControlChange(); }
                render(graph, input, output, 0, frames, true);
            }
            const auto expected = variant <= 1 ? Issue::silence : variant <= 3 ? Issue::nonfinite
                : variant == 4 ? Issue::clipping : variant == 5 ? Issue::correctionRange : variant == 6 ? Issue::changed : Issue::headroom;
            ProcessGraph::RmsMatch result;
            correct &= graph.readRmsMatch(result) && result.metric == Metric::shortTermLoudness && result.issue == expected
                && !graph.applyRmsMatch() && graph.rmsMatchWetTrimDb() == 0 && graph.rmsMatchReferenceTrimDb() == 0;
            if (variant == 1) correct &= result.referenceRms > .09 && result.wetRms > .09; // DC retained in raw diagnostics.
            check("loudness silence/DC/nonfinite/clipping/range/control/headroom safety " + juce::String(variant), correct);
            graph.stop();
        }
        ProcessGraph oversampled;
        addGain(oversampled, .5f, 0);
        bool correct = oversampled.setOversamplingFactor(2).isEmpty() && oversampled.prepare(48000, 256).isEmpty();
        const int latency = oversampled.pdcLatency;
        const size_t settle = 24000 + size_t(oversampled.preparedInputHistory().warmupCoverageSamples);
        const auto osInput = tone(48000, settle + 144000);
        Pcm osOutput{std::vector<float>(osInput[0].size()), std::vector<float>(osInput[0].size())};
        oversampled.running = true; correct &= oversampled.requestLoudnessMatch();
        render(oversampled, osInput, osOutput, 0, osInput[0].size(), true);
        ProcessGraph::RmsMatch result;
        correct &= oversampled.readRmsMatch(result) && result.issue == Issue::none && result.measuredFrames == 144000
            && result.settleFrames == settle && oversampled.pdcLatency == latency
            && std::abs(result.differenceDb - 20 * std::log10(.5)) < .005;
        feedMatch(oversampled, 480001, .1f, .1f);
        correct &= oversampled.readRmsMatch(result) && result.issue == Issue::expired && !oversampled.applyRmsMatch();
        oversampled.running = false;
        correct &= oversampled.readRmsMatch(result) && result.issue == Issue::stopped && !oversampled.requestLoudnessMatch();
        oversampled.stop();
        check("loudness oversampling uses base-rate aligned 3s/window and retains expiry/stopped checks", correct);
    }
    {
        ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        bool passed = graph.prepare(8000, 256).isEmpty();
        // Stopped authoring supports direct replacement/deletion before the
        // next prepare. Old observations must detach before parameter deletion.
        graph.lanes[0]->slots[0]->processor = std::make_unique<Builtin>("Trim");
        passed &= graph.prepare(8000, 256).isEmpty() && captureMatch(graph, .1f, .1f);
        auto* amount = dynamic_cast<Builtin*>(graph.lanes[0]->slots[0]->processor.get())->amount;
        *amount = -3; *amount = 0;
        ProcessGraph::RmsMatch result;
        passed &= graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed;
        graph.running = false; graph.lanes[0]->slots.clear();
        passed &= graph.prepare(8000, 256).isEmpty();
        graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        passed &= graph.prepare(8000, 256).isEmpty();
        graph.lanes.clear();
        passed &= graph.prepare(8000, 256) == "Invalid processing graph topology.";
        graph.stop();
        check("RMS observers survive stopped processor replacement/slot deletion/malformed topology", passed);
    }
    // Independent source-time oracle: neither the reference delay nor the
    // graph's slot/bypass buffers supply the expected samples.
    for (double sampleRate : {8000.0, 48000.0, 96000.0})
        for (const auto delays : {std::array<int, 3>{0, 0, 0}, std::array<int, 3>{7, 19, 11},
                                 std::array<int, 3>{513, 31, 257}})
        {
            ProcessGraph graph; graph.protection = false; graph.addLane();
            graph.lanes[0]->gainDb = -6; graph.lanes[0]->pan = .5f;
            graph.lanes[1]->gainDb = -3; graph.master.gainDb = -4;
            const auto insert = [](Lane& lane, int delay, float gain)
            {
                auto slot = std::make_unique<Slot>();
                slot->processor = std::make_unique<FixedDelay>(delay, gain);
                lane.slots.push_back(std::move(slot));
            };
            insert(*graph.lanes[0], delays[0], .5f);
            insert(*graph.lanes[1], delays[1], -.25f);
            insert(graph.master, delays[2], .5f);
            graph.referenceInput = true;
            const int latency = std::max(delays[0], delays[1]) + delays[2];
            const bool ready = graph.prepare(sampleRate, 256).isEmpty();
            bool correct = ready && !graph.referenceInput && graph.pdcLatency == latency
                && graph.preparedInputHistory().warmupCoverageSamples >= uint64_t(latency);
            const int ramp = int(sampleRate * .02);
            const std::array<int, 5> lengths{ramp + latency + 33, ramp, latency + 4096, ramp, latency + 101};
            int count = 0; for (int length : lengths) count += length;
            juce::AudioBuffer<float> stimulus(2, count), buffer(2, ProcessGraph::maxFrames);
            stimulus.clear();
            // Isolated stereo impulses verify actual delay and unity reference
            // gain, while the later signal also discriminates ramp shape.
            for (int ch = 0; ch < 2; ++ch)
            {
                stimulus.setSample(ch, 0, ch == 0 ? .6f : -.4f);
                stimulus.setSample(ch, lengths[0] + ramp + 5, ch == 0 ? -.3f : .7f);
                for (int i = 1000; i < count; ++i)
                    stimulus.addSample(ch, i, .1f * std::sin(float(i) * (.013f + ch * .017f)));
            }
            const float lane0 = juce::Decibels::decibelsToGain(-6.0f);
            const float lane1 = juce::Decibels::decibelsToGain(-3.0f);
            const float master = juce::Decibels::decibelsToGain(-4.0f);
            const std::array<int, 6> pattern{1, 17, 255, 513, 2047, 8192};
            int offset = 0, iteration = 0; double worst = 0;
            for (int phase = 0; ready && phase < int(lengths.size()); ++phase)
            {
                if (phase == 1) graph.referenceInput = true;
                if (phase == 3) graph.referenceInput = false;
                for (int phaseOffset = 0; phaseOffset < lengths[size_t(phase)];)
                {
                    const int frames = std::min(pattern[size_t(iteration++ % int(pattern.size()))],
                                                lengths[size_t(phase)] - phaseOffset);
                    for (int ch = 0; ch < 2; ++ch) buffer.copyFrom(ch, 0, stimulus, ch, offset, frames);
                    // Deliberate input/output aliasing requires original source
                    // capture before either output channel is written.
                    graph.process(buffer.getArrayOfReadPointers(), 2, buffer.getArrayOfWritePointers(), 2, frames);
                    for (int i = 0; i < frames; ++i)
                    {
                        const float mix = phase == 0 || phase == 4 ? 0.0f : phase == 2 ? 1.0f
                            : phase == 1 ? float(phaseOffset + i + 1) / float(ramp)
                                         : 1.0f - float(phaseOffset + i + 1) / float(ramp);
                        const int sourceIndex = offset + i - latency;
                        for (int ch = 0; ch < 2; ++ch)
                        {
                            const float sourceValue = sourceIndex >= 0 ? stimulus.getSample(ch, sourceIndex) : 0;
                            const float wetGain = (.5f * lane0 * (ch == 0 ? .5f : 1.0f) - .25f * lane1) * .5f;
                            const float expected = ((1 - mix) * wetGain + mix) * sourceValue * master;
                            worst = std::max(worst, std::abs(double(buffer.getSample(ch, i)) - expected));
                        }
                    }
                    offset += frames; phaseOffset += frames;
                }
            }
            correct &= worst < 2e-5;
            check("whole-chain reference PDC/20ms blend/return/aliased PCM " + juce::String(sampleRate)
                + "/" + juce::String(latency), correct);
            cases.getReference(cases.size() - 1).getDynamicObject()->setProperty("maximumError", worst);
        }
    {
        ProcessGraph graph; graph.protection = false;
        auto lane = std::make_unique<Slot>(); auto master = std::make_unique<Slot>();
        auto* laneProcessor = new FixedDelay(3000, .5f);
        auto* masterProcessor = new FixedDelay(3000, .5f);
        lane->processor.reset(laneProcessor); master->processor.reset(masterProcessor);
        graph.lanes[0]->slots.push_back(std::move(lane)); graph.master.slots.push_back(std::move(master));
        bool advanced = graph.prepare(48000, 256).isEmpty(); graph.referenceInput = true;
        juce::AudioBuffer<float> input(2, 256), output(2, 256); input.clear();
        for (int block = 0; block < 4; ++block)
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        input.setSample(0, 255, .8f); input.setSample(1, 255, -.4f);
        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256); input.clear();
        for (int block = 0; block < 64; ++block)
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        // Both long delay states must have consumed the impulse during the
        // audition. Returning after its entire tail passed cannot replay it.
        advanced &= laneProcessor->delay.position == (69 * 256) % 3000
                 && masterProcessor->delay.position == (69 * 256) % 3000;
        graph.referenceInput = false;
        for (int block = 0; block < 28; ++block)
        {
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
            advanced &= output.getMagnitude(0, 256) == 0;
        }
        check("reference audition advances lane/master effects without frozen tail replay", advanced);
    }
    {
        ProcessGraph graph; graph.master.gainDb = 6;
        graph.lanes[0]->mute = true; graph.lanes[0]->pan = 1; graph.lanes[0]->gainDb = -60;
        graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        *dynamic_cast<Builtin*>(graph.lanes[0]->slots[0]->processor.get())->amount = -12;
        graph.master.slots.push_back(library.builtin("Trim"));
        *dynamic_cast<Builtin*>(graph.master.slots[0]->processor.get())->amount = -12;
        const bool ready = graph.prepare(48000, 256).isEmpty(); graph.referenceInput = true;
        juce::AudioBuffer<float> input(2, 256), output(2, 256);
        for (int ch = 0; ch < 2; ++ch) juce::FloatVectorOperations::fill(input.getWritePointer(ch), .8f, 256);
        for (int block = 0; block < 4; ++block)
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check("reference retains final protection/clip indicator/pre-clamp meter", ready
            && near(output.getSample(0, 255), 1) && near(output.getSample(1, 255), 1) && graph.clipped
            && near(graph.outputPeak, .8f * juce::Decibels::decibelsToGain(6.0f)));
        graph.protection = false;
        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check("reference bypasses bus controls/lane/master inserts and retains MASTER gain", ready
            && near(output.getSample(0, 255), .8f * juce::Decibels::decibelsToGain(6.0f))
            && near(output.getSample(1, 255), .8f * juce::Decibels::decibelsToGain(6.0f)));
        graph.master.mute = true;
        for (int block = 0; block < 4; ++block)
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        // 960-sample mute ramp finishes inside the fourth 256-frame block;
        // its earlier samples still belong to the valid transition.
        const bool muteEndpoint = output.getSample(0, 255) == 0 && output.getSample(1, 255) == 0;
        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check("reference MASTER mute reaches zero and stays silent after its ramp", ready
            && muteEndpoint && output.getMagnitude(0, 256) == 0);
        graph.master.mute = false; graph.master.gainDb = 0;
        input.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
        input.setSample(1, 0, std::numeric_limits<float>::infinity());
        graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check("reference sanitizes nonfinite original source", ready
            && output.getSample(0, 0) == 0 && output.getSample(1, 0) == 0 && graph.nonFiniteSamples == 2);
        const auto withoutReference = graph.session(); graph.referenceInput = false;
        const auto processed = graph.session();
        check("temporary reference toggle/buffers never enter generated session", withoutReference["referenceInput"].isVoid()
            && juce::JSON::toString(withoutReference) == juce::JSON::toString(processed));
        auto passive = processed.clone(); passive.getDynamicObject()->setProperty("referenceInput", true);
        graph.referenceInput = true;
        check("unknown session extension remains passive and preserves lossless round trip",
            graph.loadSession(passive, library).isEmpty() && !graph.referenceInput
            && bool(graph.session()["referenceInput"]));
        graph.referenceInput = true;
        check("prepare always returns audition to processed", graph.prepare(48000, 256).isEmpty() && !graph.referenceInput);
    }
    for (const auto gain : {1.0f, 0.5f})
    {
        constexpr int latency = 37;
        auto graph = std::make_unique<ProcessGraph>();
        auto slot = std::make_unique<Slot>();
        slot->processor = std::make_unique<FixedDelay>(latency, gain);
        graph->lanes[0]->slots.push_back(std::move(slot));
        const bool ready = graph->prepare(48000, 256).isEmpty();
        graph->running = ready;
        bool passed = ready && graph->pdcLatency == latency && graph->setDifferenceAudition(true);
        juce::AudioBuffer<float> input(2, 256), output(2, 256);
        const auto stimulus = [](int channel, int frame)
        { return (channel ? -1.0f : 1.0f) * (0.02f + .001f * float(frame % 83)); };
        constexpr int bound = 12 * 256;
        for (int frame = 0; frame < bound; frame += 256)
        {
            for (int ch = 0; ch < 2; ++ch)
                for (int n = 0; n < 256; ++n) input.setSample(ch, n, stimulus(ch, frame + n));
            graph->process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
            if (frame < 1024) continue;
            for (int ch = 0; ch < 2; ++ch)
                for (int n = 0; n < 256; ++n)
                {
                    const auto value = output.getSample(ch, n);
                    const auto expected = .5f * (gain - 1) * stimulus(ch, frame + n - latency);
                    passed &= gain == 1 ? value == 0 : std::abs(value - expected) < 2e-7;
                }
        }
        check(gain == 1 ? "delta monitor exactly cancels a delayed unity graph" : "delta monitor subtracts the PDC-aligned stereo input",
            passed && !graph->requestRmsMatch());
        graph->stop();
        check("stopping clears temporary delta monitoring", !graph->differenceAuditionActive());
    }
    const auto spectralId = juce::String("spectral-resonance");
    auto spectralSlot = library.builtin(spectralId);
    auto* spectral = dynamic_cast<SpectralProcessor*>(spectralSlot->processor.get());
    check("builtin directory constructs the actual spectral algorithm", spectral != nullptr
        && spectralSlot->description.name == "Spectral Resonance"
        && spectralSlot->identity["value"].toString() == spectralId);
    check("unknown builtin never falls back to High-pass", !library.builtin("unrecognised-effect")->processor);
    check("builtin version lookup rejects future versions", !PluginLibrary::findBuiltin(spectralId, 2));
    if (spectral)
    {
        spectral->setParameterPlain("depth", .8f);
        spectral->setParameterPlain("maxCut", 5);
        spectral->setParameterPlain("mix", .6f);
        spectral->setParameterPlain("lowHz", 500);
        spectral->setParameterPlain("highHz", 9000);
        spectral->setParameterPlain("delta", 1);
        ProcessGraph original; original.protection = false;
        original.lanes[0]->slots.push_back(std::move(spectralSlot));
        juce::String captureError;
        const auto document = original.session(&captureError);
        ProcessGraph recall;
        check("spectral nondefault controls survive session load/save", captureError.isEmpty()
            && recall.loadSession(document, library).isEmpty() && !recall.hasMissing()
            && recall.session()["lanes"][0]["slots"][0]["state"].toString()
                == document["lanes"][0]["slots"][0]["state"].toString());
        auto* low = dynamic_cast<juce::AudioParameterFloat*>(spectral->getParameters()[5]);
        auto* high = dynamic_cast<juce::AudioParameterFloat*>(spectral->getParameters()[6]);
        low->setValueNotifyingHost(low->convertTo0to1(4000));
        high->setValueNotifyingHost(high->convertTo0to1(2000));
        check("generic parameter invalid pair fails fresh graph capture", original.session(&captureError).isVoid()
            && captureError.isNotEmpty());
        high->setValueNotifyingHost(high->convertTo0to1(9000));
        check("corrected pair recovers fresh graph capture", !original.session(&captureError).isVoid()
            && captureError.isEmpty());
        juce::MemoryBlock valid;
        valid.fromBase64Encoding(document["lanes"][0]["slots"][0]["state"].toString());
        const auto putLe = [](juce::MemoryBlock& bytes, size_t offset, uint32_t bits)
        {
            auto* destination = static_cast<unsigned char*>(bytes.getData());
            for (size_t index = 0; index < 4; ++index)
                destination[offset + index] = static_cast<unsigned char>(bits >> (8 * index));
        };
        for (int variant = 0; variant < 7; ++variant)
        {
            auto rejected = document.clone(); auto bytes = valid;
            if (variant == 0) bytes.reset();
            if (variant == 1) bytes.setSize(bytes.getSize() - 1);
            if (variant == 2) putLe(bytes, 0, 0);
            if (variant == 3) putLe(bytes, 4, 0x7fc00000u);
            if (variant == 4) { putLe(bytes, 24, 0x457a0000u); putLe(bytes, 28, 0x44fa0000u); }
            auto slotRecord = rejected["lanes"][0]["slots"][0];
            slotRecord.getDynamicObject()->setProperty("state", bytes.toBase64Encoding());
            if (variant == 5) slotRecord["identity"].getDynamicObject()->setProperty("builtinVersion", 2);
            if (variant == 6)
            {
                slotRecord.getDynamicObject()->setProperty("builtin", "future-spectral");
                slotRecord["identity"].getDynamicObject()->setProperty("value", "future-spectral");
            }
            ProcessGraph missing;
            bool retained = missing.loadSession(rejected, library).isEmpty() && missing.hasMissing()
                && missing.prepare(48000, 256).isNotEmpty();
            missing.release();
            for (int round = 0; round < 3; ++round)
            {
                const auto savedMissing = missing.session(&captureError);
                retained &= captureError.isEmpty()
                    && savedMissing["lanes"][0]["slots"][0]["state"].toString() == bytes.toBase64Encoding()
                    && juce::JSON::toString(savedMissing["lanes"][0]["slots"][0]["identity"])
                        == juce::JSON::toString(slotRecord["identity"])
                    && missing.loadSession(savedMissing, library).isEmpty() && missing.hasMissing();
            }
            check("spectral bad/empty/future state retained missing variant " + juce::String(variant), retained);
        }
    }
    for (double sampleRate : {44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0})
        for (int arrangement = 0; arrangement < 4; ++arrangement)
        {
            ProcessGraph graph; graph.protection = false;
            auto insert = library.builtin(spectralId);
            auto* processor = dynamic_cast<SpectralProcessor*>(insert->processor.get());
            processor->setParameterPlain("depth", 0);
            auto* bypass = insert.get();
            graph.lanes[0]->slots.push_back(std::move(insert));
            float coefficient = 1;
            // Independent expected analysis sizes; do not derive the oracle
            // from the processor or the graph's latency report.
            int latency = sampleRate <= 48000 ? 2048 : sampleRate <= 96000 ? 4096 : 8192;
            if (arrangement == 0)
            {
                auto trim = library.builtin("Trim");
                auto* amount = dynamic_cast<Builtin*>(trim->processor.get())->amount;
                *amount = -6.020599913f;
                // The existing JUCE convenience range quantizes this control
                // to .01 dB. Reference the actual selected plain value.
                coefficient = float(std::pow(10.0, double(amount->get()) / 20.0));
                graph.lanes[0]->slots.push_back(std::move(trim));
            }
            if (arrangement == 1)
            {
                graph.addLane(); graph.lanes.back()->mute = false;
                auto inverse = std::make_unique<Slot>(); inverse->processor = std::make_unique<FixedDelay>(0, -1.0f);
                graph.lanes.back()->slots.push_back(std::move(inverse)); coefficient = 0;
            }
            if (arrangement == 2)
            {
                auto masterSpectral = library.builtin(spectralId);
                dynamic_cast<SpectralProcessor*>(masterSpectral->processor.get())->setParameterPlain("depth", 0);
                graph.master.slots.push_back(std::move(masterSpectral)); latency *= 2;
            }
            const auto prepared = graph.prepare(sampleRate, 256);
            check("spectral graph PDC rate/arrangement " + juce::String(sampleRate) + "/" + juce::String(arrangement),
                prepared.isEmpty() && graph.pdcLatency == latency);
            if (prepared.isNotEmpty()) { graph.release(); continue; }
            constexpr int count = 24576;
            juce::AudioBuffer<float> stimulus(2, count), blockInput(2, ProcessGraph::maxFrames), blockOutput(2, ProcessGraph::maxFrames);
            for (int channel = 0; channel < 2; ++channel)
                for (int index = 0; index < count; ++index)
                    stimulus.setSample(channel, index, .12f * std::sin(float(index) * (.031f + channel * .017f)));
            const std::array<int, 8> pattern{1, 255, 256, 511, 512, 513, 2047, 8192};
            double worstError = 0, squareError = 0;
            int offset = 0, iteration = 0;
            while (offset < count)
            {
                const int frames = std::min(pattern[size_t(iteration++ % int(pattern.size()))], count - offset);
                if (arrangement == 3) bypass->bypass = offset >= 6000 && offset < 16000;
                for (int channel = 0; channel < 2; ++channel)
                    blockInput.copyFrom(channel, 0, stimulus, channel, offset, frames);
                graph.process(blockInput.getArrayOfReadPointers(), 2, blockOutput.getArrayOfWritePointers(), 2, frames);
                for (int channel = 0; channel < 2; ++channel)
                    for (int index = 0; index < frames; ++index)
                    {
                        const int source = offset + index - latency;
                        const float expected = source >= 0 ? coefficient * stimulus.getSample(channel, source) : 0;
                        const double difference = std::abs(double(blockOutput.getSample(channel, index)) - expected);
                        worstError = std::max(worstError, difference); squareError += difference * difference;
                    }
                offset += frames;
            }
            check("spectral graph delay-aligned serial/parallel/master/bypass PCM "
                + juce::String(sampleRate) + "/" + juce::String(arrangement),
                worstError <= 1e-5 && std::sqrt(squareError / (2 * count)) <= 1e-6);
            auto* observation = cases.getReference(cases.size() - 1).getDynamicObject();
            observation->setProperty("maximumError", worstError);
            observation->setProperty("rmsError", std::sqrt(squareError / (2 * count)));
            observation->setProperty("maximumLimit", 1e-5); observation->setProperty("rmsLimit", 1e-6);
            observation->setProperty("referenceGain", coefficient);
            graph.release();
        }
    {
        ProcessGraph unhealthy;
        auto invalidQuality = library.builtin("harmonic-color-4x");
        invalidQuality->description.name = "Invalid color quality fixture";
        invalidQuality->processor = std::make_unique<ColorProcessor>(3);
        unhealthy.lanes[0]->slots.push_back(std::move(invalidQuality));
        juce::String captureError;
        check("unprepared color cannot be adopted as successful silent processor", unhealthy.prepare(48000, 256).contains("Harmonic Color"));
        unhealthy.release();
        check("failed fresh color state capture refuses whole graph document", unhealthy.session(&captureError).isVoid()
            && captureError.contains("Harmonic Color state capture failed"));
    }
    for (int factor : {4, 8})
    {
        const auto id = "harmonic-color-" + juce::String(factor) + "x";
        auto slot = library.builtin(id);
        auto* color = dynamic_cast<ColorProcessor*>(slot->processor.get());
        check("color provider constructs fixed quality " + id, color && slot->identity["value"].toString() == id
            && !PluginLibrary::findBuiltin(id, 2));
        if (!color) continue;
        color->setParameterPlain("drive", 12); color->setParameterPlain("bias", .25f);
        color->setParameterPlain("mix", .5f); color->setParameterPlain("trim", -3);
        ProcessGraph source; source.protection = false; source.lanes[0]->slots.push_back(std::move(slot));
        juce::String error; const auto document = source.session(&error);
        ProcessGraph recall;
        check("color nondefault state survives graph reload " + id, error.isEmpty()
            && recall.loadSession(document, library).isEmpty() && !recall.hasMissing()
            && recall.session()["lanes"][0]["slots"][0]["state"].toString()
                == document["lanes"][0]["slots"][0]["state"].toString());
        juce::MemoryBlock valid; valid.fromBase64Encoding(document["lanes"][0]["slots"][0]["state"].toString());
        auto mismatched = document.clone();
        mismatched["lanes"][0]["slots"][0]["identity"].getDynamicObject()->setProperty("value", "future-color");
        check("color identity alias mismatch rejects document without replacing existing graph " + id,
            recall.loadSession(mismatched, library).contains("Invalid built-in identity") && !recall.hasMissing()
            && recall.session()["lanes"][0]["slots"][0]["state"].toString() == valid.toBase64Encoding());
        for (int variant = 0; variant < 7; ++variant)
        {
            auto rejected = document.clone(); auto bytes = valid;
            auto putLe = [&](size_t offset, uint32_t bits)
            {
                auto* destination = static_cast<unsigned char*>(bytes.getData());
                for (size_t n = 0; n < 4; ++n) destination[offset + n] = static_cast<unsigned char>(bits >> (8 * n));
            };
            if (variant == 0) bytes.reset();
            if (variant == 1) bytes.setSize(bytes.getSize() - 1);
            if (variant == 2) putLe(0, 0);
            if (variant == 3) putLe(4, factor == 4 ? 8u : 4u);
            if (variant == 4) putLe(8, 0x7fc00000u);
            auto record = rejected["lanes"][0]["slots"][0];
            record.getDynamicObject()->setProperty("state", bytes.toBase64Encoding());
            if (variant == 5) record["identity"].getDynamicObject()->setProperty("builtinVersion", 2);
            if (variant == 6)
            {
                record.getDynamicObject()->setProperty("builtin", "future-color");
                record["identity"].getDynamicObject()->setProperty("value", "future-color");
            }
            ProcessGraph missing;
            bool retained = missing.loadSession(rejected, library).isEmpty() && missing.hasMissing()
                && missing.prepare(48000, 256).isNotEmpty();
            missing.release();
            for (int round = 0; round < 3; ++round)
            {
                const auto captured = missing.session(&error);
                retained = retained && error.isEmpty() && captured["lanes"].isArray() && captured["lanes"].size() > 0
                    && captured["lanes"][0]["slots"].isArray() && captured["lanes"][0]["slots"].size() > 0
                    && captured["lanes"][0]["slots"][0]["state"].toString() == bytes.toBase64Encoding()
                    && juce::JSON::toString(captured["lanes"][0]["slots"][0]["identity"]) == juce::JSON::toString(record["identity"])
                    && missing.loadSession(captured, library).isEmpty() && missing.hasMissing();
            }
            check("color invalid state remains missing across saves " + id + "/" + juce::String(variant), retained);
        }
        for (double sampleRate : {44100., 48000., 96000.})
            for (int arrangement = 0; arrangement < 4; ++arrangement)
            {
                ProcessGraph graph; graph.protection = false;
                auto colorSlot = library.builtin(id); auto* bypass = colorSlot.get();
                graph.lanes[0]->slots.push_back(std::move(colorSlot));
                const auto otherId = "harmonic-color-" + juce::String(factor == 4 ? 8 : 4) + "x";
                int latency = factor == 4 ? 131 : 139; double coefficient = 1;
                if (arrangement == 0)
                {
                    auto trim = library.builtin("Trim"); auto* amount = dynamic_cast<Builtin*>(trim->processor.get())->amount;
                    *amount = -6.020599913f; coefficient = std::pow(10., double(amount->get()) / 20.);
                    graph.lanes[0]->slots.push_back(std::move(trim));
                }
                if (arrangement == 1)
                {
                    graph.addLane(); graph.lanes.back()->mute = false;
                    graph.lanes.back()->slots.push_back(library.builtin(otherId));
                    auto inverse = std::make_unique<Slot>(); inverse->processor = std::make_unique<FixedDelay>(0, -1.f);
                    graph.lanes.back()->slots.push_back(std::move(inverse)); latency = 139; coefficient = 0;
                }
                if (arrangement == 2) { graph.master.slots.push_back(library.builtin(otherId)); latency = 270; }
                // The inverse fixture is deliberately not a persisted provider.
                // Its parallel PCM/PDC qualification uses the independent zero
                // reference; actual session reload covers only real providers.
                const bool canReload = arrangement != 1;
                const auto frozen = canReload ? graph.session() : juce::var(); ProcessGraph reloaded;
                const bool ready = graph.prepare(sampleRate, 256).isEmpty() && graph.pdcLatency == latency
                    && (!canReload || (reloaded.loadSession(frozen, library).isEmpty() && reloaded.prepare(sampleRate, 256).isEmpty()
                        && reloaded.pdcLatency == latency));
                check((canReload ? "color graph and fresh reload PDC " : "color mixed-quality parallel PDC ")
                    + id + "/" + juce::String(sampleRate) + "/" + juce::String(arrangement), ready);
                if (!ready) { graph.release(); reloaded.release(); continue; }
                constexpr int count = 12288;
                juce::AudioBuffer<float> input(2, ProcessGraph::maxFrames), output(2, ProcessGraph::maxFrames), recalled(2, ProcessGraph::maxFrames);
                const std::array<int, 8> pattern{1, 255, 256, 511, 512, 513, 2047, 8192};
                double maximum = 0, square = 0, reloadMaximum = 0; int offset = 0, iteration = 0;
                auto signal = [](int at, int channel) { return at < 0 ? 0.f : .12f * std::sin(float(at) * (.031f + float(channel) * .017f)); };
                while (offset < count)
                {
                    const int frames = std::min(pattern[size_t(iteration++ % int(pattern.size()))], count - offset);
                    if (arrangement == 3)
                    {
                        bypass->bypass = offset >= 2000 && offset < 8000;
                        reloaded.lanes[0]->slots[0]->bypass = bypass->bypass.load();
                    }
                    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < frames; ++n) input.setSample(ch, n, signal(offset + n, ch));
                    graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, frames);
                    if (canReload) reloaded.process(input.getArrayOfReadPointers(), 2, recalled.getArrayOfWritePointers(), 2, frames);
                    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < frames; ++n)
                    {
                        const double difference = std::abs(double(output.getSample(ch, n)) - coefficient * signal(offset + n - latency, ch));
                        maximum = std::max(maximum, difference); square += difference * difference;
                        if (canReload) reloadMaximum = std::max(reloadMaximum, std::abs(double(output.getSample(ch, n)) - recalled.getSample(ch, n)));
                    }
                    offset += frames;
                }
                const double rms = std::sqrt(square / (2 * count));
                check((canReload ? "color serial/master/bypass neutral PCM and fresh reload " : "color mixed-quality parallel neutral null PCM ")
                    + id + "/" + juce::String(sampleRate) + "/" + juce::String(arrangement),
                    maximum <= 1e-5 && rms <= 1e-6 && reloadMaximum <= 1e-5);
                auto* observation = cases.getReference(cases.size() - 1).getDynamicObject();
                observation->setProperty("maximumError", maximum); observation->setProperty("rmsError", rms);
                observation->setProperty("reloadMaximumError", reloadMaximum); observation->setProperty("latency", latency);
                observation->setProperty("persistentReloadQualified", canReload);
                graph.release(); reloaded.release();
            }
    }
    ProcessGraph e;
    e.protection = false;
    juce::AudioBuffer<float> in(2, 256), out(2, 256);
    in.clear();
    for (int ch = 0; ch < 2; ++ch)
        juce::FloatVectorOperations::fill(in.getWritePointer(ch), 0.2f, 256);
    auto run = [&]() { e.process(in.getArrayOfReadPointers(), 2, out.getArrayOfWritePointers(), 2, 256); };
    check("prepare stereo engine", e.prepare(48000, 256).isEmpty());
    run();
    check("unity passthrough", near(out.getSample(0, 255), 0.2f) && near(out.getSample(1, 255), 0.2f));
    e.release();
    auto a = library.builtin("Trim"), b = library.builtin("Trim");
    *dynamic_cast<Builtin *>(a->processor.get())->amount = -6.0206f;
    *dynamic_cast<Builtin *>(b->processor.get())->amount = -6.0206f;
    e.lanes[0]->slots.push_back(std::move(a));
    e.lanes[0]->slots.push_back(std::move(b));
    e.prepare(48000, 256);
    run();
    check("serial multiplication", near(out.getSample(0, 255), 0.05f));
    e.release();
    e.lanes[0]->slots.clear();
    e.addLane();
    e.lanes[1]->mute = false;
    e.prepare(48000, 256);
    run();
    check("parallel sum has no hidden normalization", near(out.getSample(0, 255), 0.4f));
    e.lanes[1]->mute = true;
    for (int j = 0; j < 8; ++j)
        run();
    check("mute ramps to silence", near(out.getSample(0, 255), 0.2f));
    e.lanes[1]->mute = false;
    e.lanes[0]->solo = true;
    for (int j = 0; j < 8; ++j)
        run();
    check("solo gates other lanes", near(out.getSample(0, 255), 0.2f));
    e.lanes[0]->pan = 1;
    for (int j = 0; j < 8; ++j)
        run();
    check("right pan and centered unity law",
          near(out.getSample(0, 255), 0) && near(out.getSample(1, 255), 0.2f));
    e.release();
    e.lanes[0]->pan = 0;
    e.lanes[0]->solo = false;
    e.lanes[1]->mute = false;
    auto delay = std::make_unique<Slot>();
    delay->processor = std::make_unique<FixedDelay>(64);
    e.lanes[0]->slots.push_back(std::move(delay));
    auto negative = std::make_unique<Slot>();
    negative->processor = std::make_unique<FixedDelay>(512, -1.0f);
    e.lanes[1]->slots.push_back(std::move(negative));
    e.prepare(48000, 256);
    float worst = 0;
    for (int j = 0; j < 12; ++j)
    {
        for (int i = 0; i < 256; ++i)
        {
            float x = 0.15f * std::sin(static_cast<float>(j * 256 + i) * 0.03f);
            in.setSample(0, i, x);
            in.setSample(1, i, x);
        }
        run();
        worst = juce::jmax(worst, out.getMagnitude(0, 256));
    }
    check("parallel delay alignment cancellation", worst < 1e-6f && e.pdcLatency == 512);
    e.release();
    e.lanes[1]->slots.clear();
    e.lanes[1]->mute = true;
    e.lanes[0]->slots[0]->bypass = true;
    e.prepare(48000, 256);
    in.clear();
    in.setSample(0, 0, 0.5f);
    in.setSample(1, 0, 0.5f);
    run();
    check("bypass retains plugin latency", near(out.getSample(0, 0), 0) && near(out.getSample(0, 64), 0.5f));
    e.release();
    e.lanes[0]->slots[0]->bypass = false;
    e.prepare(48000, 256);
    in.clear();
    in.setSample(0, 255, 0.5f);
    in.setSample(1, 255, 0.5f);
    run();
    e.lanes[0]->slots[0]->bypass = true;
    in.clear();
    for (int j = 0; j < 400; ++j)
        run();
    e.lanes[0]->slots[0]->bypass = false;
    run();
    check("state advances through long bypass without replaying old tail", out.getMagnitude(0, 256) == 0);
    e.release();
    e.lanes[0]->slots.clear();
    e.lanes[1]->mute = true;
    e.prepare(48000, 256);
    in.clear();
    in.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
    in.setSample(1, 0, std::numeric_limits<float>::infinity());
    run();
    check("nonfinite input sanitization", near(out.getSample(0, 0), 0) && e.nonFiniteSamples == 2);
    juce::AudioBuffer<float> huge(2, ProcessGraph::maxFrames + 1);
    juce::FloatVectorOperations::fill(huge.getWritePointer(0), 1, huge.getNumSamples());
    e.process(nullptr, 0, huge.getArrayOfWritePointers(), 2, huge.getNumSamples());
    check("oversized callbacks fail to silence",
          e.oversizedBlocks == 1 && huge.getMagnitude(0, huge.getNumSamples()) == 0);
    e.release();
    e.lanes[1]->mute = false;
    e.protection = true;
    e.prepare(48000, 256);
    for (int ch = 0; ch < 2; ++ch)
        juce::FloatVectorOperations::fill(in.getWritePointer(ch), 0.8f, 256);
    run();
    check("explicit output protection and clip indicator", near(out.getSample(0, 255), 1) && e.clipped);
    e.stop();
    e.lanes[0]->slots.push_back(library.builtin("Trim"));
    e.lanes[0]->gainDb = -3;
    e.lanes[1]->pan = -0.3f;
    auto saved = e.session();
    ProcessGraph restored;
    check("session restores valid graph", restored.loadSession(saved, library).isEmpty());
    check("session preserves mixer and inserts",
          restored.lanes.size() == 2 && near(restored.lanes[0]->gainDb, -3) &&
              restored.lanes[0]->slots.size() == 1 && near(restored.lanes[1]->pan, -0.3f));
    auto invalid = juce::JSON::parse(juce::JSON::toString(saved));
    invalid.getDynamicObject()->setProperty("schema", 99);
    check("invalid session leaves existing graph intact",
          restored.loadSession(invalid, library).isNotEmpty() && restored.lanes.size() == 2);
    auto bad = juce::JSON::parse(juce::JSON::toString(saved));
    bad["lanes"][0].getDynamicObject()->setProperty("gainDb", 999);
    check("session rejects unsafe gain", restored.loadSession(bad, library).isNotEmpty());
    auto document = saved.clone();
    auto extension = juce::JSON::parse("{\"nested\":[{\"future\":\"kept\"},17,true]}");
    document.getDynamicObject()->setProperty("name", "Listening room");
    document.getDynamicObject()->setProperty("futureRoot", extension.clone());
    document.getDynamicObject()->setProperty("liveCapture", extension.clone());
    document.getDynamicObject()->setProperty("graphRequest", extension.clone());
    document["audio"].getDynamicObject()->setProperty("foreignBinding", extension.clone());
    document["lanes"][0].getDynamicObject()->setProperty("futureLane", "first");
    document["lanes"][1].getDynamicObject()->setProperty("futureLane", "second");
    document["lanes"][0]["slots"][0].getDynamicObject()->setProperty("futureSlot", extension.clone());
    document["master"].getDynamicObject()->setProperty("name", "Monitor bus");
    document["master"].getDynamicObject()->setProperty("pan", 0.25);
    document["master"].getDynamicObject()->setProperty("solo", true);
    document["master"].getDynamicObject()->setProperty("futureMaster", extension.clone());
    ProcessGraph retained;
    check("extended legacy document loads", retained.loadSession(document, library).isEmpty());
    document["futureRoot"].getDynamicObject()->setProperty("mutatedInput", true);
    auto roundTrip = retained.session();
    check("session name and complete master metadata survive reload", roundTrip["name"].toString() == "Listening room"
        && retained.master.name == "Monitor bus" && near(retained.master.pan, 0.25f) && retained.master.solo);
    // Saved master metadata survives reload; rendering uses the steady single
    // master gain from the first sample, independent of the retained pan hint.
    e.master.pan = 0.25f; e.master.solo = true;
    const bool preparedRoundTrip = e.prepare(48000, 256).isEmpty() && retained.prepare(48000, 256).isEmpty();
    juce::AudioBuffer<float> originalOutput(2, 256), loadedOutput(2, 256);
    e.process(in.getArrayOfReadPointers(), 2, originalOutput.getArrayOfWritePointers(), 2, 256);
    retained.process(in.getArrayOfReadPointers(), 2, loadedOutput.getArrayOfWritePointers(), 2, 256);
    float roundTripResidual = 0;
    for (int channel = 0; channel < 2; ++channel)
        for (int sample = 0; sample < 256; ++sample)
            roundTripResidual = juce::jmax(roundTripResidual, std::abs(originalOutput.getSample(channel, sample) - loadedOutput.getSample(channel, sample)));
    check("saved master initialization retains original PCM after reload", preparedRoundTrip && roundTripResidual <= 2e-6f);
    e.release(); retained.release();
    check("loaded document is detached from caller mutations", roundTrip["futureRoot"]["mutatedInput"].isVoid());
    check("old live and graph tickets are stripped from ordinary capture", roundTrip["liveCapture"].isVoid() && roundTrip["graphRequest"].isVoid());
    const auto encodedExtension = juce::JSON::toString(extension);
    for (int iteration = 0; iteration < 3; ++iteration)
    {
        check("deep session extensions survive round trip " + juce::String(iteration),
            juce::JSON::toString(roundTrip["futureRoot"]) == encodedExtension
            && juce::JSON::toString(roundTrip["audio"]["foreignBinding"]) == encodedExtension
            && juce::JSON::toString(roundTrip["master"]["futureMaster"]) == encodedExtension
            && juce::JSON::toString(roundTrip["lanes"][0]["slots"][0]["futureSlot"]) == encodedExtension);
        check("extended document reload " + juce::String(iteration), retained.loadSession(roundTrip, library).isEmpty());
        roundTrip = retained.session();
    }
    roundTrip["futureRoot"].getDynamicObject()->setProperty("mutatedSnapshot", true);
    check("returned snapshot is detached from retained graph", retained.session()["futureRoot"]["mutatedSnapshot"].isVoid());
    std::swap(retained.lanes[0], retained.lanes[1]);
    retained.lanes[0]->slots.push_back(std::move(retained.lanes[1]->slots[0]));
    retained.lanes[1]->slots.clear();
    auto reordered = retained.session();
    check("extensions follow moved lane and slot rather than old indices", reordered["lanes"][0]["futureLane"].toString() == "second"
        && reordered["lanes"][1]["futureLane"].toString() == "first"
        && juce::JSON::toString(reordered["lanes"][0]["slots"][0]["futureSlot"]) == encodedExtension);
    auto wrongName = reordered.clone(); wrongName.getDynamicObject()->setProperty("name", 42);
    check("invalid name does not replace graph or retained extensions", retained.loadSession(wrongName, library).isNotEmpty()
        && retained.session()["name"].toString() == "Listening room");
    auto futureSchema = reordered.clone(); futureSchema.getDynamicObject()->setProperty("schema", 3);
    check("future schema is rejected without a lossy downgrade", retained.loadSession(futureSchema, library).isNotEmpty()
        && juce::JSON::toString(retained.session()) == juce::JSON::toString(reordered));
    auto tooLarge = reordered.clone();
    tooLarge.getDynamicObject()->setProperty("oversizedExtension", juce::String(std::string(32 * 1024 * 1024, 'x')));
    check("oversized retained document is rejected before graph replacement", retained.loadSession(tooLarge, library).isNotEmpty()
        && juce::JSON::toString(retained.session()) == juce::JSON::toString(reordered));
    auto legacy = saved.clone(); legacy.getDynamicObject()->setProperty("schema", 1);
    legacy.getDynamicObject()->removeProperty("deviceBindings");
    for (auto& lane : *legacy["lanes"].getArray())
        for (auto& slot : *lane["slots"].getArray())
        { slot.getDynamicObject()->removeProperty("identity"); slot.getDynamicObject()->removeProperty("locator"); }
    const auto legacyBytes = juce::JSON::toString(legacy);
    ProcessGraph migrated;
    check("schema1 golden remains loadable", migrated.loadSession(legacy, library).isEmpty());
    const auto migratedState = migrated.session();
    check("migration emits schema2 and does not alter caller input", session::version(migratedState) == 2 && juce::JSON::toString(legacy) == legacyBytes);
    check("legacy migration does not infer binding platform", migratedState["deviceBindings"][0]["platform"].toString() == "unknown"
        && migratedState["lanes"][0]["slots"][0]["locator"]["platform"].toString() == "unknown");
    check("schema2 builtin identity is explicit", migratedState["lanes"][0]["slots"][0]["identity"]["format"].toString() == "Internal"
        && migratedState["lanes"][0]["slots"][0]["identity"]["value"].toString() == "Trim");
    auto unknown = migratedState.clone(); auto* unknownSlot = unknown["lanes"][0]["slots"][0].getDynamicObject();
    unknownSlot->setProperty("builtin", ""); unknownSlot->setProperty("identity", session::identity("AU", "au-component", "future-component"));
    auto foreignLocator = session::locator("macos", "/Library/Audio/Plug-Ins/Components/Future.component", "");
    unknownSlot->setProperty("locator", foreignLocator); unknownSlot->setProperty("futureProvider", extension.clone());
    ProcessGraph unsupported;
    check("unknown foreign format opens as retained missing node", unsupported.loadSession(unknown, library).isEmpty()
        && unsupported.hasMissing() && unsupported.prepare(48000, 256).isNotEmpty());
    for (int iteration = 0; iteration < 3; ++iteration)
    {
        const auto exported = unsupported.session();
        check("foreign identity and opaque state retained " + juce::String(iteration),
            exported["lanes"][0]["slots"][0]["identity"]["value"].toString() == "future-component"
            && exported["lanes"][0]["slots"][0]["state"].toString() == unknown["lanes"][0]["slots"][0]["state"].toString()
            && juce::JSON::toString(exported["lanes"][0]["slots"][0]["futureProvider"]) == encodedExtension
            && unsupported.loadSession(exported, library).isEmpty());
    }
    auto futureBuiltin = migratedState.clone();
    futureBuiltin["lanes"][0]["slots"][0]["identity"].getDynamicObject()->setProperty("builtinVersion", 99);
    check("future builtin version retains state and blocks execution", unsupported.loadSession(futureBuiltin, library).isEmpty()
        && unsupported.hasMissing() && unsupported.prepare(48000, 256).isNotEmpty()
        && int(unsupported.session()["lanes"][0]["slots"][0]["identity"]["builtinVersion"]) == 99);
    auto required = migratedState.clone(); required.getDynamicObject()->setProperty("requiredFeatures", juce::var(juce::Array<juce::var>{"future-routing"}));
    check("unknown required graph semantics never execute", migrated.loadSession(required, library).isNotEmpty() && !migrated.hasMissing());
    ProcessGraph large;
    auto missing = std::make_unique<Slot>();
    missing->missingState.setSize(8 * 1024 * 1024 + 1, true);
    large.lanes[0]->slots.push_back(std::move(missing));
    juce::String oversizedError;
    check("state too large prevents serializing session",
          large.session(&oversizedError).isVoid() && oversizedError.isNotEmpty());
    // Compare fresh preparation against an already settled graph as well as
    // the independently known unity output. Matching two fresh ramps alone
    // would hide an initialization target that differs from normal processing.
    for (double selectedRate : {44100.0, 48000.0, 96000.0})
        for (bool soloCase : {false, true})
        {
            ProcessGraph fresh, settled;
            for (auto* graph : {&fresh, &settled})
            {
                graph->protection = false;
                if (soloCase) { graph->addLane(); graph->lanes[1]->solo = true; }
                else { graph->master.pan = .75f; graph->master.solo = true; }
            }
            bool consistent = fresh.prepare(selectedRate, 256).isEmpty()
                           && settled.prepare(selectedRate, 256).isEmpty();
            juce::AudioBuffer<float> excitation(2, 2048), reference(2, 2048), actual(2, 2048);
            for (int j = 0; j < 2048; ++j)
            {
                excitation.setSample(0, j, float(.13 + .02 * std::sin(.031 * j)));
                excitation.setSample(1, j, float(-.09 + .015 * std::cos(.047 * j)));
            }
            settled.process(excitation.getArrayOfReadPointers(), 2, reference.getArrayOfWritePointers(), 2, 2048);
            const int chunks[] = {1, 7, 256, 17, 31}; int at = 0, chunk = 0;
            while (at < 1024)
            {
                const int frames = juce::jmin(chunks[chunk++ % 5], 1024 - at);
                const float* inputs[] = {excitation.getReadPointer(0, at), excitation.getReadPointer(1, at)};
                float* expected[] = {reference.getWritePointer(0, at), reference.getWritePointer(1, at)};
                float* outputs[] = {actual.getWritePointer(0, at), actual.getWritePointer(1, at)};
                settled.process(inputs, 2, expected, 2, frames);
                fresh.process(inputs, 2, outputs, 2, frames);
                for (int c = 0; c < 2; ++c) for (int j = 0; j < frames; ++j)
                    consistent &= std::isfinite(outputs[c][j]) && near(outputs[c][j], expected[c][j])
                               && near(outputs[c][j], inputs[c][j]);
                at += frames;
            }
            check(juce::String(soloCase ? "prepared solo exclusion" : "prepared master steady gain")
                  + " starts consistent at " + juce::String(selectedRate), consistent);
        }
    auto *summary = new juce::DynamicObject();
    summary->setProperty("suite", "offline engine");
    summary->setProperty("failed", failed);
    summary->setProperty("count", cases.size());
    summary->setProperty("cases", juce::var(cases));
    return juce::var(summary);
}
#if AURA_ENABLE_CLAP
static void runClapStateNoticeChecks(PluginLibrary& library, const PluginRecord& description,
    juce::DynamicLibrary& fixture, const std::function<void(const juce::String&, bool)>& check)
{
    const auto mode = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapOpaqueStateMode"));
    const auto edit = reinterpret_cast<int (*)(double, int)>(fixture.getFunction("AuraClapOpaqueStateEdit"));
    check("CLAP state notice native opaque fixture available", mode && edit); if (!mode || !edit) return;
    const auto create = [&]
    { mode(1); auto slot = library.create(description, 48000, 257); mode(0); return slot; };
    struct Notice final : juce::AudioProcessorListener
    {
        void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override {}
        void audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails& d) override
        { ++count; flags &= d.nonParameterStateChanged && !d.latencyChanged && !d.programChanged && !d.parameterInfoChanged; }
        int count = 0; bool flags = true;
    };
    constexpr int rate = 48000;
    for (bool loudness : {false, true}) for (bool master : {false, true}) for (int phase = 0; phase < 5; ++phase)
    {
        auto graph = std::make_unique<ProcessGraph>(); graph->protection = false; auto slot = create();
        auto* plugin = slot ? dynamic_cast<ClapPlugin*>(slot->processor.get()) : nullptr;
        const auto label = juce::String("CLAP state notice / ") + (loudness ? "LUFS" : "RMS")
            + (master ? " / MASTER" : " / branch") + " / phase" + juce::String(phase);
        check(label + " actual native plugin loads", plugin && plugin->getParameters().size() == 1);
        if (!plugin || plugin->getParameters().size() != 1) continue;
        plugin->getParameters()[0]->setValueNotifyingHost(.5f); // Exposed gain1, opaque gain2.
        (master ? graph->master : *graph->lanes[0]).slots.push_back(std::move(slot));
        bool ready = graph->prepare(rate, 257).isEmpty(); graph->running = true;
        ready &= loudness ? graph->requestLoudnessMatch() : graph->requestRmsMatch();
        uint64_t frame = 0; juce::AudioBuffer<float> pcm(2, 257), output(2, 257);
        const auto feed = [&](int frames)
        {
            while (frames > 0)
            {
                const int count = std::min(frames, 257);
                for (int n = 0; n < count; ++n)
                { const auto v = float(.1 * std::sin(2 * std::numbers::pi * 1000 * double(frame + uint64_t(n)) / rate));
                  pcm.setSample(0, n, v); pcm.setSample(1, n, -.5f * v); }
                graph->process(pcm.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, count);
                frame += uint64_t(count); frames -= count;
            }
        };
        if (phase > 0) feed(phase == 1 ? rate / 2 + 257 : int(rate * (loudness ? 3.5 : 1.5)));
        ProcessGraph::RmsMatch result;
        if (phase >= 2) ready &= graph->readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::none
            && std::abs(result.differenceDb - 20 * std::log10(2.)) < 1e-5;
        if (phase >= 3) { ready &= graph->applyRmsMatch(); feed(rate / 50); }
        check(label + " prepares known real native gain comparison", ready);
        Notice notice; plugin->addListener(&notice);
        const auto generation = graph->controlChangeGeneration(); const auto parameter = plugin->getParameters()[0]->getValue();
        const int supported = edit(.5, 1); if (phase == 4) edit(2, 1);
        const int notifications = phase == 4 ? 2 : 1;
        check(label + " real plugin can call host state extension", supported == 1);
        check(label + " JUCE receives only the opaque-state flag", notice.count == notifications && notice.flags);
        check(label + " exact generation advance without parameter refresh", graph->controlChangeGeneration() == generation + uint64_t(notifications)
              && plugin->getParameters()[0]->getValue() == parameter);
        check(label + " no latency or lifecycle restart requested", !graph->repreparePending() && !graph->needsReprepare());
        if (phase >= 2)
            check(label + " completed result cannot be reused", graph->readRmsMatch(result)
                  && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph->applyRmsMatch());
        feed(rate / 50 + 257);
        check(label + " requested and measuring captures reject changed state", graph->readRmsMatch(result)
              && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph->applyRmsMatch());
        check(label + " old applied trims return to unity", graph->rmsMatchWetTrimDb() == 0 && graph->rmsMatchReferenceTrimDb() == 0);
        // Find the actual last packet length independently of production buffers.
        const int finalIndex = ((rate / 50 + 257 - 1) % 257);
        const auto expected = float(.1 * std::sin(2 * std::numbers::pi * 1000 * double(frame - 1) / rate)) * (phase == 4 ? 2.f : .5f);
        check(label + " native new programme PCM has no old attenuation", std::abs(output.getSample(0, finalIndex) - expected) < 2e-7f
              && std::abs(output.getSample(1, finalIndex) + .5f * expected) < 2e-7f);
        plugin->removeListener(&notice); graph->stop();
    }
    {
        auto slot = create(); auto* plugin = slot ? dynamic_cast<ClapPlugin*>(slot->processor.get()) : nullptr;
        bool valid = plugin != nullptr;
        if (plugin)
        {
            juce::MemoryBlock initial, changed, restored; plugin->getStateInformation(initial);
            edit(.5, 1); plugin->getStateInformation(changed); plugin->setStateInformation(initial.getData(), int(initial.getSize()));
            plugin->getStateInformation(restored); valid &= initial.getSize() == 16 && changed.getSize() == 16 && changed != initial && restored == initial;
        }
        check("CLAP state notice opt-in opaque state really saves and restores", valid);
    }
    {
        auto slot = create(); auto* plugin = slot ? dynamic_cast<ClapPlugin*>(slot->processor.get()) : nullptr;
        bool valid = plugin != nullptr;
        if (plugin)
        {
            plugin->prepareToPlay(rate, 257); plugin->getParameters()[0]->setValueNotifyingHost(.75f);
            edit(.5, 1); valid &= plugin->getParameters()[0]->getValue() == .75f;
            juce::AudioBuffer<float> pcm(2, 257); for (int ch = 0; ch < 2; ++ch) juce::FloatVectorOperations::fill(pcm.getWritePointer(ch), .1f, 257);
            juce::MidiBuffer midi; plugin->processBlock(pcm, midi);
            for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 257; ++n) valid &= std::abs(pcm.getSample(ch, n) - .075f) < 1e-7f;
            plugin->releaseResources();
        }
        check("CLAP state notice does not erase a queued host parameter edit", valid);
    }
}
#endif
juce::var runHostedTests(const juce::File &file)
{
    PluginLibrary library;
    auto descriptions = library.scan(file);
    juce::Array<juce::var> checks;
    int failed = 0;
    auto check = [&](const juce::String &name, bool ok)
    {
        auto *o = new juce::DynamicObject();
        o->setProperty("name", name);
        o->setProperty("passed", ok);
        checks.add(juce::var(o));
        if (!ok)
            ++failed;
    };
    check("controlled descriptors discovered", !descriptions.isEmpty());
    if (!descriptions.isEmpty() && descriptions[0].pluginFormatName == "VST3")
    {
        const auto first = descriptions[0];
        check("controlled VST3 scanner captures complete component CID", vst3::validCid(first.nativeId));
        const auto copy = library.descriptionsFromJson(library.descriptionsToJson(descriptions));
        check("scanner JSON preserves complete VST3 CID", copy.size() == descriptions.size() && copy[0].nativeId == first.nativeId);
        auto legacy = library.create(static_cast<const juce::PluginDescription&>(first), 48000, 256);
        check("legacy VST3 descriptions remain explicitly weak and loadable", legacy->processor
            && legacy->identity["kind"].toString() == "legacy-juce32");
        if (legacy->processor)
        {
            auto* plugin = dynamic_cast<juce::AudioPluginInstance*>(legacy->processor.get());
            const auto preset = plugin && plugin->getVST3Client() ? plugin->getVST3Client()->getPreset() : juce::MemoryBlock();
            auto corrupt = preset;
            if (corrupt.getSize() > 48) std::memset(static_cast<unsigned char*>(corrupt.getData()) + 40, 0xff, 8);
            check("VST3 CID parser rejects out-of-container chunk lists", !preset.isEmpty() && vst3::presetCid(corrupt).isEmpty());
            corrupt = preset;
            if (corrupt.getSize() > 40) std::memset(static_cast<unsigned char*>(corrupt.getData()) + 8, 'Z', 32);
            check("VST3 CID parser rejects malformed class IDs", !preset.isEmpty() && vst3::presetCid(corrupt).isEmpty());
            ProcessGraph graph; legacy->identity.getDynamicObject()->setProperty("futureIdentity", "legacy extension");
            graph.lanes[0]->slots.push_back(std::move(legacy)); const auto* original = graph.lanes[0]->slots[0].get();
            const auto source = juce::JSON::toString(graph.session()["lanes"][0]["slots"][0]);
            const auto wires = graph.routingConnections(); const auto copied = graph.duplicateSlot(0,0,0,library);
            check("healthy legacy VST3 machine copy qualifies actual runtime CID without rewriting source identity", copied.isEmpty()
                && graph.lanes[0]->slots.size() == 2 && graph.lanes[0]->slots[0].get() == original
                && graph.lanes[0]->slots[1]->identity["kind"].toString() == "vst3-cid"
                && graph.lanes[0]->slots[1]->identity["value"].toString() == first.nativeId
                && graph.lanes[0]->slots[1]->identity["futureIdentity"].toString() == "legacy extension"
                && source == juce::JSON::toString(graph.session()["lanes"][0]["slots"][0]) && graph.routingConnections() == wires);
        }
        PluginLibrary upgrade; upgrade.remember(PluginRecord(static_cast<const juce::PluginDescription&>(first)));
        upgrade.remember(first, true);
        check("fresh native VST3 scan upgrades legacy catalog entry in place", upgrade.catalog.size() == 1 && upgrade.catalog[0].nativeId == first.nativeId);
        auto lowerCase = first; lowerCase.nativeId = first.nativeId.toLowerCase(); upgrade.remember(lowerCase, true);
        check("VST3 CID case variants share one canonical catalog entry", upgrade.catalog.size() == 1 && upgrade.catalog[0].nativeId == first.nativeId.toUpperCase());
    }
    if (!descriptions.isEmpty())
    {
        PluginLibrary refreshed;
        const auto original = descriptions[0]; refreshed.remember(original);
        auto updated = original; updated.name += " / updated display"; updated.version = "2.0";
        const bool native = (updated.pluginFormatName == "CLAP" || updated.pluginFormatName == "LV2") && updated.nativeId.isNotEmpty();
        if (native) updated.uniqueId ^= 12345;
        refreshed.remember(updated, true);
        check("fresh scanner result refreshes one stable catalog entry", refreshed.catalog.size() == 1
            && refreshed.catalog[0].name == updated.name && refreshed.catalog[0].version == "2.0"
            && refreshed.catalog[0].nativeId == original.nativeId);
        refreshed.remember(original);
        check("session recall cannot overwrite fresh plugin catalog metadata", refreshed.catalog.size() == 1
            && refreshed.catalog[0].name == updated.name && refreshed.catalog[0].version == "2.0");
        auto otherFormat = updated; otherFormat.pluginFormatName = "OtherFormat";
        refreshed.remember(otherFormat, true);
        check("catalog refresh never merges descriptors across formats", refreshed.catalog.size() == 2);
    }
#if AURA_ENABLE_CLAP
    if (!descriptions.isEmpty() && descriptions[0].pluginFormatName == "CLAP")
    {
        const auto mono = std::find_if(descriptions.begin(), descriptions.end(), [](const auto& plugin)
            { return plugin.nativeId == "org.aura.fixture.mono"; });
        if (mono != descriptions.end())
        {
            ProcessGraph graph; graph.protection = false;
            auto slot = library.create(*mono, 48000, 256);
            const bool monoAdmitted = slot->processor && slot->processor->getTotalNumInputChannels() == 1
                && slot->processor->getTotalNumOutputChannels() == 1;
            graph.lanes[0]->slots.push_back(std::move(slot));
            const bool ready = monoAdmitted && graph.prepare(48000, 256).isEmpty();
            juce::AudioBuffer<float> input(2, 4), output(2, 4);
            const float maximum = std::numeric_limits<float>::max();
            const std::array<float, 4> left{.5f, maximum, -maximum, maximum};
            const std::array<float, 4> right{-.25f, maximum, -maximum, -maximum};
            const std::array<float, 4> expected{.0625f, maximum * .5f, -maximum * .5f, 0.f};
            bool exact = ready;
            if (ready)
            {
                input.copyFrom(0, 0, left.data(), int(left.size()));
                input.copyFrom(1, 0, right.data(), int(right.size()));
                graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 4);
                for (int ch = 0; ch < 2; ++ch)
                    for (int frame = 0; frame < 4; ++frame)
                        exact &= output.getSample(ch, frame) == expected[size_t(frame)];
            }
            check("mono CLAP receives a finite stereo average and duplicates its output without a plugin fault",
                exact && !graph.hasPluginFailure() && graph.nonFiniteSamples.load() == 0);
        }
        const auto first = descriptions[0];
        PluginLibrary imported;
        const auto copied = imported.descriptionsFromJson(library.descriptionsToJson(descriptions));
        check("scanner JSON retains exact native CLAP IDs", copied.size() == descriptions.size()
            && copied[0].nativeId == first.nativeId && first.nativeId.isNotEmpty());
        auto renamed = first; renamed.name = "Renamed display label"; renamed.uniqueId ^= 12345;
        auto exact = library.create(renamed, 48000, 256);
        auto* exactClap = dynamic_cast<ClapPlugin*>(exact->processor.get());
        check("native CLAP identity survives display name and hash changes", exactClap && exactClap->getNativeId() == first.nativeId);
        auto wrong = first; wrong.nativeId = "org.aura.missing-id";
        auto unavailable = library.create(wrong, 48000, 256);
        check("wrong native CLAP ID never falls back to legacy hash", unavailable->processor == nullptr);
        check("failed plugin load retains supplied native identity", unavailable->identity["kind"].toString() == "clap-id"
            && unavailable->identity["value"].toString() == wrong.nativeId);
        ProcessGraph missingIdentity; missingIdentity.lanes[0]->slots.push_back(std::move(unavailable));
        const auto missingSaved = missingIdentity.session();
        check("missing native CLAP identity survives schema2 reload", missingIdentity.loadSession(missingSaved, library).isEmpty()
            && missingIdentity.hasMissing() && missingIdentity.session()["lanes"][0]["slots"][0]["identity"]["value"].toString() == wrong.nativeId);
        juce::DynamicLibrary fixture(file.getFullPathName());
        auto portMode = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapPortMode"));
        check("controlled port fixture export exists", portMode != nullptr);
        if (portMode)
        {
            for (const int variant : {1, 2, 8})
            {
                portMode(variant);
                auto candidate = library.create(first, 48000, 256);
                bool processed = candidate->processor != nullptr;
                if (processed)
                {
                    auto& processor = *candidate->processor;
                    processor.prepareToPlay(48000, 256);
                    juce::AudioBuffer<float> audio(2, 256);
                    juce::FloatVectorOperations::fill(audio.getWritePointer(0), .2f, 256);
                    juce::FloatVectorOperations::fill(audio.getWritePointer(1), .6f, 256);
                    juce::MidiBuffer events; processor.processBlock(audio, events);
                    processed = std::abs(audio.getSample(0, 255) - .1f) < 1e-6f
                        && std::abs(audio.getSample(1, 255) - .3f) < 1e-6f;
                    processor.releaseResources();
                }
                check("unspecified main stereo port type processes PCM variant " + juce::String(variant), processed);
            }
            for (const int variant : {3, 4, 5, 6, 7})
            {
                portMode(variant);
                const auto rejected = library.create(first, 48000, 256);
                check("invalid or unsupported port layout rejected variant " + juce::String(variant), !rejected->processor);
            }
            portMode(0);
        }
        auto auxiliaryMode = reinterpret_cast<void (*)(int,int)>(fixture.getFunction("AuraClapAuxiliaryMode"));
        auto auxiliaryStat = reinterpret_cast<int (*)(int)>(fixture.getFunction("AuraClapAuxiliaryStat"));
        check("CLAP silent auxiliary fixture controls exist", auxiliaryMode && auxiliaryStat);
        if (auxiliaryMode && auxiliaryStat)
        {
            const auto runPcm = [](juce::AudioPluginInstance& processor, int frames)
            {
                juce::AudioBuffer<float> pcm(2, frames);
                juce::FloatVectorOperations::fill(pcm.getWritePointer(0), .2f, frames);
                juce::FloatVectorOperations::fill(pcm.getWritePointer(1), .6f, frames);
                juce::MidiBuffer midi; processor.processBlock(pcm, midi);
                return std::abs(pcm.getSample(0, frames - 1) - .1f) < 1e-6f
                    && std::abs(pcm.getSample(1, frames - 1) - .3f) < 1e-6f;
            };
            for (int variant : {1, 2, 3, 4, 5, 13, 15})
            {
                auxiliaryMode(variant, 0);
                auto candidate = library.create(first, 48000, 256);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool valid = clap && clap->getTotalNumInputChannels() == 2 && clap->getBusCount(true) == 2
                    && PluginLibrary::validAudioLayout(*clap, false)
                    && clap->getBus(true, 1)->getLastEnabledLayout() == (variant == 2 || variant == 15
                        ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo())
                    && !clap->canAddBus(true) && !clap->canRemoveBus(true);
                if (clap)
                {
                    clap->prepareToPlay(48000, 256);
                    valid &= !clap->activationFailed() && runPcm(*clap, 256) && runPcm(*clap, 1);
                    clap->releaseResources();
                    juce::MemoryBlock state; clap->getStateInformation(state);
                    clap->setStateInformation(state.getData(), (int)state.getSize());
                    clap->prepareToPlay(48000, 256);
                    valid &= !clap->activationFailed() && runPcm(*clap, 127);
                    clap->releaseResources();
                }
                check("CLAP auxiliary stays silent across processing and native restore variant " + juce::String(variant),
                    valid && auxiliaryStat(0) == 0 && auxiliaryStat(1) == 3 && auxiliaryStat(2) == 0);
            }
            auxiliaryMode(15, 0);
            {
                auto candidate = library.create(static_cast<const juce::PluginDescription&>(first), 48000, 256, {}, first.nativeId, true);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool valid = clap && clap->getTotalNumInputChannels() == 3 && clap->getTotalNumOutputChannels() == 2
                    && PluginLibrary::validAudioLayout(*clap, true);
                if (clap)
                {
                    auto wrongShape = clap->getBusesLayout(); wrongShape.inputBuses.getReference(1) = juce::AudioChannelSet::stereo();
                    valid &= !clap->setBusesLayout(wrongShape) && clap->getTotalNumInputChannels() == 3;
                    clap->prepareToPlay(48000, 256);
                    auto disabled = clap->getBusesLayout(); disabled.inputBuses.getReference(1) = juce::AudioChannelSet::disabled();
                    valid &= !clap->activationFailed() && !clap->setBusesLayout(disabled);
                    juce::AudioBuffer<float> shortView(2, 1); shortView.setSample(0, 0, .2f); shortView.setSample(1, 0, .6f);
                    juce::MidiBuffer midi; clap->processBlock(shortView, midi);
                    valid &= shortView.getMagnitude(0, 1) == 0 && auxiliaryStat(3) == 0 && !clap->activationFailed();
                    const auto render = [&](int frames)
                    {
                        juce::AudioBuffer<float> pcm(3, frames);
                        for (int n = 0; n < frames; ++n)
                        {
                            const double left = .125 + double(n % 4) * .0625;
                            const double right = -.25 - double(n % 3) * .03125;
                            pcm.setSample(0, n, .2f); pcm.setSample(1, n, .6f);
                            pcm.setSample(2, n, float((left + right) * .5));
                        }
                        clap->processBlock(pcm, midi);
                        bool correct = !clap->activationFailed();
                        for (int n = 0; n < frames; ++n)
                        {
                            const float key = float((.125 + double(n % 4) * .0625 - .25 - double(n % 3) * .03125) * .5);
                            correct &= std::abs(pcm.getSample(0, n) - .1f * (1.0f + key)) < 1e-6f
                                && std::abs(pcm.getSample(1, n) - .3f * (1.0f + key)) < 1e-6f
                                && pcm.getSample(2, n) == key;
                        }
                        return correct;
                    };
                    for (int frames : {256, 1, 127}) valid &= render(frames);
                    clap->releaseResources();
                    juce::MemoryBlock state; clap->getStateInformation(state);
                    clap->setStateInformation(state.getData(), int(state.getSize()));
                    clap->prepareToPlay(48000, 256);
                    valid &= !state.isEmpty() && render(1);
                    clap->releaseResources();
                }
                check("CLAP mono detector forwards exact three-channel PCM and retains native shape across state restore",
                    valid && auxiliaryStat(3) == 4 && auxiliaryStat(1) == 0 && auxiliaryStat(0) == 0 && auxiliaryStat(2) == 0);
            }
            auxiliaryMode(15, 0);
            {
                auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
                auto mainGain = library.builtin("Trim"); // Real persistable neutral main path.
                auto detector = library.create(static_cast<const juce::PluginDescription&>(first), 48000, 256, {}, first.nativeId, true);
                const auto mainId = mainGain->instanceId, detectorId = detector->instanceId;
                graph->lanes[0]->slots.push_back(std::move(mainGain)); graph->lanes[0]->slots.push_back(std::move(detector));
                std::vector<ProcessGraph::RouteConnection> cables;
                for (int ch = 0; ch < 2; ++ch)
                {
                    cables.push_back({"INPUT", ch, mainId, ch, 0});
                    cables.push_back({mainId, ch, detectorId, ch, 0});
                    cables.push_back({"INPUT", ch, detectorId, ch, 1});
                    cables.push_back({detectorId, ch, "OUTPUT", ch, 0});
                }
                bool valid = graph->setHostMix(0, 1, .25f) && graph->setRoutingConnections(cables).isEmpty();
                juce::String error; const auto saved = graph->session(&error);
                auto restored = std::make_unique<ProcessGraph>();
                valid &= error.isEmpty() && restored->loadSession(saved, library).isEmpty()
                    && restored->lanes[0]->slots.size() == 2 && restored->lanes[0]->slots[1]->externalSidechain
                    && restored->lanes[0]->slots[1]->hostMix == .25f && restored->routingConnections() == cables;
                const bool prepared = graph->prepare(48000, 256).isEmpty() && restored->prepare(48000, 256).isEmpty();
                valid &= prepared && graph->pdcLatency == 0 && restored->pdcLatency == 0;
                const auto render = [&](ProcessGraph& target, int frames, bool bypass)
                {
                    juce::AudioBuffer<float> pcm(2, frames);
                    const auto input = [](int n, int ch)
                    { return ch ? -.25f - float(n % 3) * .03125f : .125f + float(n % 4) * .0625f; };
                    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < frames; ++n) pcm.setSample(ch, n, input(n, ch));
                    target.process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, frames);
                    bool correct = !target.hasPluginFailure();
                    for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < frames; ++n)
                    {
                        const double key = (double(input(n, 0)) + double(input(n, 1))) * .5;
                        const double original = input(n, ch);
                        const double expected = bypass ? original : original * (.875 + .125 * key);
                        correct &= std::abs(double(pcm.getSample(ch, n)) - expected) < 1e-6;
                    }
                    return correct;
                };
                if (prepared)
                    for (int frames : {256, 1, 127}) valid &= render(*graph, frames, false) && render(*restored, frames, false);
                graph->stop(); restored->stop();
                graph->lanes[0]->slots[1]->bypass = true;
                const bool bypassPrepared = graph->prepare(48000, 256).isEmpty();
                valid &= bypassPrepared;
                if (bypassPrepared) valid &= render(*graph, 127, true);
                graph->stop();
                check("actual CLAP mono key averages both stereo cables and changes wet PCM while HOST MIX bypass and session reload retain programme",
                    valid && auxiliaryStat(3) == 7 && auxiliaryStat(1) == 0 && auxiliaryStat(0) == 0 && auxiliaryStat(2) == 0);
            }
            auxiliaryMode(14, 0);
            {
                auto candidate = library.create(static_cast<const juce::PluginDescription&>(first), 48000, 256, {}, first.nativeId, true);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool valid = clap && PluginLibrary::validAudioLayout(*clap, true);
                if (clap)
                {
                    clap->prepareToPlay(48000, 256);
                    auto disabled = clap->getBusesLayout(); disabled.inputBuses.getReference(1) = juce::AudioChannelSet::disabled();
                    valid &= !clap->activationFailed() && !clap->setBusesLayout(disabled) && PluginLibrary::validAudioLayout(*clap, true);
                    for (int frames : {256, 1, 127})
                    {
                        juce::AudioBuffer<float> pcm(4, frames);
                        for (int n = 0; n < frames; ++n)
                        {
                            pcm.setSample(0,n,.2f); pcm.setSample(1,n,.6f);
                            pcm.setSample(2,n,.125f + float(n % 4) * .0625f);
                            pcm.setSample(3,n,-.25f - float(n % 3) * .03125f);
                        }
                        juce::MidiBuffer midi; clap->processBlock(pcm,midi);
                        for (int n = 0; n < frames; ++n)
                            valid &= std::abs(pcm.getSample(0,n)-.1f)<1e-6f && std::abs(pcm.getSample(1,n)-.3f)<1e-6f;
                    }
                    clap->releaseResources();
                }
                check("CLAP stereo sidechain delivers exact full detector PCM with nonconstant flags and no main crosstalk",
                    valid && auxiliaryStat(3)==3 && auxiliaryStat(1)==0 && auxiliaryStat(2)==0);
                ProcessGraph sidechain;
                sidechain.lanes[0]->slots.push_back(library.create(first,48000,256));
                const auto* original = sidechain.lanes[0]->slots[0]->processor.get();
                const auto id = sidechain.lanes[0]->slots[0]->instanceId;
                const bool enabled = sidechain.canExternalSidechain(0,0) && sidechain.setExternalSidechain(0,0,true).isEmpty();
                const auto document = sidechain.session(); ProcessGraph restored;
                check("CLAP stopped sidechain change uses fresh identity-preserving instance and saved detector semantics",
                    enabled && sidechain.lanes[0]->slots[0]->processor.get()!=original
                    && sidechain.lanes[0]->slots[0]->instanceId==id && sidechain.lanes[0]->slots[0]->identity["value"].toString()==first.nativeId
                    && restored.loadSession(document,library).isEmpty() && !restored.hasMissing()
                    && restored.lanes[0]->slots[0]->processor && restored.lanes[0]->slots[0]->externalSidechain
                    && PluginLibrary::validAudioLayout(*restored.lanes[0]->slots[0]->processor,true)
                    && sidechain.setExternalSidechain(0,0,false).isEmpty() && PluginLibrary::validAudioLayout(*sidechain.lanes[0]->slots[0]->processor,false));
            }
            auxiliaryMode(14, 0);
            {
                bool correct = true;
                for (float mix : {0.0f, .25f, 1.0f})
                {
                    auto graph = std::make_unique<ProcessGraph>(); graph->protection = false;
                    auto mainGain = std::make_unique<Slot>(); mainGain->processor = std::make_unique<FixedDelay>(0, 2);
                    auto detector = library.create(static_cast<const juce::PluginDescription&>(first), 48000, 256, {}, first.nativeId, true);
                    const auto mainId = mainGain->instanceId, detectorId = detector->instanceId;
                    graph->lanes[0]->slots.push_back(std::move(mainGain)); graph->lanes[0]->slots.push_back(std::move(detector));
                    std::vector<ProcessGraph::RouteConnection> cables;
                    for (int ch = 0; ch < 2; ++ch)
                    {
                        cables.push_back({"INPUT", ch, mainId, ch, 0});
                        cables.push_back({mainId, ch, detectorId, ch, 0});
                        cables.push_back({"INPUT", ch, detectorId, ch, 1});
                        cables.push_back({detectorId, ch, "OUTPUT", ch, 0});
                    }
                    const bool prepared = graph->setHostMix(0, 1, mix) && graph->setRoutingConnections(cables).isEmpty()
                        && graph->prepare(48000, 256).isEmpty();
                    correct &= prepared;
                    if (!prepared) continue;
                    for (int frames : {256, 1, 127})
                    {
                        juce::AudioBuffer<float> pcm(2, frames);
                        const auto input = [](int n, int ch)
                        { return ch ? -.25f - float(n % 3) * .03125f : .125f + float(n % 4) * .0625f; };
                        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < frames; ++n) pcm.setSample(ch, n, input(n, ch));
                        graph->process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, frames);
                        for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < frames; ++n)
                            correct &= pcm.getSample(ch, n) == (2.0f - mix) * input(n, ch);
                        correct &= !graph->hasPluginFailure();
                    }
                    graph->stop();
                }
                check("HOST MIX blends only programme while full stereo CLAP detector and zero-mix processing remain active",
                      correct && auxiliaryStat(3) == 9 && auxiliaryStat(1) == 0 && auxiliaryStat(2) == 0);
            }
            for (int variant : {6, 7, 8, 9, 10, 11, 12})
            {
                auxiliaryMode(variant, 0);
                const auto candidate = library.create(first, 48000, 256);
                check("CLAP unsupported auxiliary refuses admission variant " + juce::String(variant),
                    !candidate->processor && candidate->error.isNotEmpty() && auxiliaryStat(2) == 0);
            }
            auxiliaryMode(1, 6);
            {
                auto candidate = library.create(first, 48000, 256);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool valid = clap != nullptr;
                if (clap)
                {
                    juce::MemoryBlock state; clap->getStateInformation(state);
                    clap->setStateInformation(state.getData(), (int)state.getSize());
                    clap->prepareToPlay(48000, 256);
                    valid &= !clap->activationFailed() && runPcm(*clap, 256);
                    clap->releaseResources();
                }
                check("CLAP optional activation refusal after restore still processes silent auxiliary", valid && auxiliaryStat(0) == 0);
            }
            for (int variant : {1, 15}) for (int mutation : {1, 2, 3, 4, 5, 7})
            {
                auxiliaryMode(variant, mutation);
                auto candidate = library.create(first, 48000, 256);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool rejected = clap != nullptr;
                if (clap)
                {
                    juce::MemoryBlock state; clap->getStateInformation(state);
                    clap->setStateInformation(state.getData(), (int)state.getSize());
                    rejected &= clap->getLastError().isNotEmpty();
                    clap->prepareToPlay(48000, 256);
                    rejected &= clap->activationFailed();
                    juce::AudioBuffer<float> pcm(2, 256); pcm.clear(); pcm.addSample(0, 0, .2f);
                    juce::MidiBuffer midi; clap->processBlock(pcm, midi);
                    rejected &= pcm.getMagnitude(0, 256) == 0 && auxiliaryStat(1) == 0;
                    clap->releaseResources();
                    if (mutation == 7)
                    {
                        auxiliaryMode(variant, 0);
                        clap->setStateInformation(state.getData(), (int)state.getSize());
                        clap->prepareToPlay(48000, 256);
                        rejected &= !clap->activationFailed() && runPcm(*clap, 256);
                        clap->releaseResources();
                    }
                }
                check("CLAP mutated or rejected state cannot activate stale buffers variant " + juce::String(variant)
                    + " mutation " + juce::String(mutation), rejected);
            }
            auxiliaryMode(0, 0);
        }
        auto parameterRescan = reinterpret_cast<void (*)(int, uint32_t, int)>(fixture.getFunction("AuraClapParameterRescan"));
        check("CLAP metadata rescan fixture control exists", parameterRescan != nullptr);
        if (parameterRescan)
        {
            // This offline suite blocks JUCE's usual message loop. Pump enough
            // timer turns for the timer thread's already-posted 300ms retry.
            const auto dispatch = []
            {
                for (int n = 0; n < 25; ++n)
                { juce::Thread::sleep(20); juce::Timer::callPendingTimersSynchronously(); }
            };
            for (int deferred : {0, 1})
            {
                auto candidate = library.create(first, 48000, 256);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool valid = clap != nullptr;
                if (clap)
                {
                    clap->prepareToPlay(48000, 256);
                    const auto id = dynamic_cast<juce::HostedAudioProcessorParameter*>(clap->getParameters()[0])->getParameterID();
                    parameterRescan(1, deferred ? 7u : 4u, deferred); dispatch();
                    valid &= !clap->activationFailed() && !clap->restartPending()
                        && clap->getParameters()[0]->getName(128) == "Renamed Gain"
                        && dynamic_cast<juce::HostedAudioProcessorParameter*>(clap->getParameters()[0])->getParameterID() == id;
                    clap->getParameters()[0]->setValue(.375f);
                    juce::AudioBuffer<float> pcm(2, 256);
                    juce::FloatVectorOperations::fill(pcm.getWritePointer(0), .2f, 256);
                    juce::FloatVectorOperations::fill(pcm.getWritePointer(1), .6f, 256);
                    juce::MidiBuffer midi; clap->processBlock(pcm, midi);
                    valid &= std::abs(pcm.getSample(0, 255) - .15f) < 1e-6f
                        && std::abs(pcm.getSample(1, 255) - .45f) < 1e-6f;
                    clap->releaseResources();
                }
                check("CLAP display metadata updates keep parameter identity and live PCM deferred " + juce::String(deferred), valid);
            }
            for (int mutation : {0, 2, 3, 4, 5, 6, 7, 8})
            {
                auto candidate = library.create(first, 48000, 256);
                auto* clap = dynamic_cast<ClapPlugin*>(candidate->processor.get());
                bool rejected = clap != nullptr;
                if (clap)
                {
                    clap->prepareToPlay(48000, 256);
                    parameterRescan(mutation, mutation ? 4u : 8u, 1); dispatch();
                    rejected &= clap->activationFailed() && clap->getLastError().contains("topology changed");
                    clap->releaseResources(); clap->prepareToPlay(48000, 256);
                    rejected &= clap->activationFailed();
                    juce::AudioBuffer<float> pcm(2, 256); pcm.clear(); pcm.addSample(0, 0, .2f);
                    juce::MidiBuffer midi; clap->processBlock(pcm, midi);
                    rejected &= pcm.getMagnitude(0, 256) == 0;
                    clap->releaseResources();
                }
                check("CLAP ALL or mislabelled critical INFO cannot resume stale processing mutation " + juce::String(mutation), rejected);
            }
        }
        {
            auto stateMode = reinterpret_cast<void (*)(int,int)>(fixture.getFunction("AuraClapStateMode"));
            auto emptyMode = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapEmptyStateMode"));
            check("controlled native machine-copy failure modes exist", stateMode && emptyMode);
            if (stateMode && emptyMode)
            {
                ProcessGraph graph; graph.lanes[0]->slots.push_back(library.create(first,48000,256));
                auto* original = graph.lanes[0]->slots[0].get();
                if (original->processor && !original->processor->getParameters().isEmpty())
                {
                    original->processor->getParameters()[0]->setValueNotifyingHost(.125f);
                    const auto before = juce::JSON::toString(graph.session()); juce::String id = "unchanged";
                    stateMode(1,0); const auto capture = graph.duplicateSlot(0,0,0,library,&id); stateMode(0,0);
                    check("native machine copy state-save failure preserves exact implicit document processor and output ID", capture.isNotEmpty()
                        && before == juce::JSON::toString(graph.session()) && !graph.hasExplicitRouting()
                        && graph.lanes[0]->slots[0].get() == original && id == "unchanged");
                    emptyMode(2); const auto retained = juce::JSON::toString(graph.session());
                    const auto restore = graph.duplicateSlot(0,0,0,library,&id);
                    const bool unchanged = retained == juce::JSON::toString(graph.session()) && !graph.hasExplicitRouting()
                        && graph.lanes[0]->slots.size() == 1 && graph.lanes[0]->slots[0].get() == original && id == "unchanged";
                    emptyMode(0);
                    check("native machine copy host-detectable state-load failure refuses candidate before routing or slot adoption", restore.contains("Cannot copy machine") && unchanged);
                    // Public host API adds a control absent from native state.
                    // The native load succeeds, but the independent instance
                    // cannot reproduce this exposed parameter structure.
                    original->processor->addParameter(new juce::AudioParameterFloat("host-extra", "Host-only control", 0.0f,1.0f,.3f));
                    const auto exposedBefore = juce::JSON::toString(graph.session());
                    const auto exposed = graph.duplicateSlot(0,0,0,library,&id);
                    check("apparently successful native restore with changed exposed parameter structure refuses copy atomically", exposed.contains("parameter count changed")
                        && exposedBefore == juce::JSON::toString(graph.session()) && !graph.hasExplicitRouting()
                        && graph.lanes[0]->slots.size() == 1 && graph.lanes[0]->slots[0].get() == original && id == "unchanged");
                }
            }
        }
        auto writeMode = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapStateWriteMode"));
        auto writeResult = reinterpret_cast<int64_t (*)(int)>(fixture.getFunction("AuraClapStateWriteResult"));
        check("CLAP native state stream fixture controls exist", writeMode && writeResult);
        if (writeMode && writeResult)
        {
            for (int variant : {1, 2, 5})
            {
                ProcessGraph graph; graph.lanes[0]->slots.push_back(library.create(first, 48000, 256));
                auto* original = graph.lanes[0]->slots[0].get();
                auto* clap = dynamic_cast<ClapPlugin*>(original->processor.get());
                check("CLAP state stream instance exists variant " + juce::String(variant), clap != nullptr);
                if (!clap) continue;
                const auto before = juce::JSON::toString(graph.session());
                juce::MemoryBlock bytes; clap->getStateInformation(bytes);
                const auto valid = bytes;
                writeMode(variant); clap->getStateInformation(bytes);
                check("CLAP stream failure discards partial and historical bytes despite provider true variant " + juce::String(variant),
                    bytes.getSize() == 0 && clap->getStateSaveError().isNotEmpty() && writeResult(0) == -1);
                check("CLAP stream stays failed after a subsequent small write variant " + juce::String(variant), writeResult(1) == -1);
                juce::String error;
                check("CLAP session rejects host-detected partial state variant " + juce::String(variant),
                    graph.session(&error).isVoid() && error.isNotEmpty());
                juce::String id = "unchanged";
                const auto copyError = graph.duplicateSlot(0, 0, 0, library, &id);
                writeMode(0);
                check("CLAP failed stream copy preserves processor document routing and output ID variant " + juce::String(variant),
                    copyError.isNotEmpty() && id == "unchanged" && graph.lanes[0]->slots.size() == 1 && !graph.hasExplicitRouting()
                    && graph.lanes[0]->slots[0].get() == original && juce::JSON::toString(graph.session()) == before);
                clap->getStateInformation(bytes);
                check("CLAP next successful save clears stream failure with exact valid bytes variant " + juce::String(variant),
                    bytes == valid && clap->getStateSaveError().isEmpty());
            }
            auto slot = library.create(first, 48000, 256);
            if (auto* clap = dynamic_cast<ClapPlugin*>(slot->processor.get()))
            {
                juce::MemoryBlock normal; clap->getStateInformation(normal);
                writeMode(3); juce::MemoryBlock atLimit; clap->getStateInformation(atLimit);
                check("CLAP exact 8MiB state limit remains accepted byte-exact", atLimit.getSize() == 8 * 1024 * 1024
                    && clap->getStateSaveError().isEmpty() && atLimit == juce::MemoryBlock(atLimit.getSize(), true));
                writeMode(4); juce::MemoryBlock noop; clap->getStateInformation(noop);
                check("CLAP null zero-size write remains a valid no-op", noop == normal && clap->getStateSaveError().isEmpty());
                writeMode(0);
            }
            auto validEmptyMode = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapEmptyStateMode"));
            if (validEmptyMode)
            {
                ProcessGraph emptyGraph; emptyGraph.lanes[0]->slots.push_back(library.create(first, 48000, 256));
                auto* clap = dynamic_cast<ClapPlugin*>(emptyGraph.lanes[0]->slots[0]->processor.get());
                bool accepted = false;
                if (clap && !clap->getParameters().isEmpty())
                {
                    clap->getParameters()[0]->setValueNotifyingHost(.125f); // Native plain gain .25.
                    validEmptyMode(1);
                    juce::MemoryBlock empty("historical bytes", 16); clap->getStateInformation(empty);
                    juce::String error; const auto document = emptyGraph.session(&error);
                    juce::MemoryBlock restoredEmpty;
                    accepted = empty.getSize() == 0 && clap->getStateSaveError().isEmpty()
                        && document.isObject() && error.isEmpty()
                        && restoredEmpty.fromBase64Encoding(document["lanes"][0]["slots"][0]["state"].toString())
                        && restoredEmpty.getSize() == 0;
                    validEmptyMode(0);
                }
                check("CLAP successful empty provider state remains accepted by session capture", accepted);
            }
        }
        auto mode = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapIdentityMode"));
        check("controlled identity fixture export exists", mode != nullptr);
        if (mode)
        {
            mode(1);
            auto duplicate = library.create(first, 48000, 256);
            check("duplicate native CLAP IDs are rejected", !duplicate->processor && duplicate->error.contains("Ambiguous"));
            mode(2);
            const auto collisions = library.scan(file);
            const bool collisionFound = collisions.size() == 4 && collisions[2].uniqueId == collisions[3].uniqueId
                && collisions[2].name == collisions[3].name && collisions[2].nativeId != collisions[3].nativeId;
            check("controlled same-name CLAP hash collision is real", collisionFound);
            if (collisionFound)
            {
                auto a = library.create(collisions[2], 48000, 256), b = library.create(collisions[3], 48000, 256);
                check("full CLAP IDs distinguish colliding descriptions", a->processor && b->processor
                    && a->identity["value"].toString() == collisions[2].nativeId && b->identity["value"].toString() == collisions[3].nativeId);
                const auto exported = imported.descriptionsFromJson(library.descriptionsToJson(collisions));
                check("scanner transport keeps both colliding native IDs", exported.size() == 4 && exported[2].nativeId != exported[3].nativeId);
                const juce::PluginDescription weak = collisions[2];
                auto ambiguous = library.create(weak, 48000, 256);
                check("legacy colliding CLAP hash does not select first match", !ambiguous->processor && ambiguous->error.contains("Ambiguous"));
            }
            mode(0);
        }
    }
    if (!descriptions.isEmpty() && descriptions[0].pluginFormatName == "CLAP")
    {
        juce::DynamicLibrary fixture(file.getFullPathName());
        auto nativeEdit = reinterpret_cast<void (*)(int, double)>(fixture.getFunction("AuraClapNativeEdit"));
        check("CLAP native-edit fixture command available", nativeEdit != nullptr);
        if (nativeEdit) for (bool active : {false, true}) for (int order : {0, 1, 2})
        {
            const auto label = "CLAP preset order " + juce::String(active ? "active " : "stopped ") + juce::String(order);
            ProcessGraph graph; graph.protection = false;
            graph.lanes[0]->slots.push_back(library.create(descriptions[0], 48000, 256));
            auto* clap = dynamic_cast<ClapPlugin*>(graph.lanes[0]->slots[0]->processor.get());
            const bool ready = clap && !clap->getParameters().isEmpty()
                && (!active || graph.prepare(48000, 256).isEmpty());
            check(label + " fixture ready", ready);
            if (!ready) continue;
            auto* parameter = clap->getParameters()[0];
            // No process/flush or timer dispatch occurs between these ordered
            // main-thread edits. Fixture native preset really changes its DSP.
            if (order != 1) parameter->setValueNotifyingHost(.75f); // Older plain gain1.5.
            nativeEdit(2, .25); // New native preset, followed by rescan VALUES.
            if (order != 0) parameter->setValueNotifyingHost(order == 1 ? .75f : .5f);
            const float expected = order == 0 ? .125f : order == 1 ? .75f : .5f;
            check(label + " cache immediately follows newest edit", parameter->getValue() == expected);
            if (!active)
            {
                juce::MemoryBlock state; clap->getStateInformation(state);
                double saved = -1;
                if (state.getSize() == sizeof(saved)) std::memcpy(&saved, state.getData(), sizeof(saved));
                check(label + " stopped save retains newest native gain", state.getSize() == sizeof(saved)
                    && saved == double(expected) * 2 && clap->getStateSaveError().isEmpty());
            }
            // Exercise the existing delayed callback, which must not undo an
            // edit that happened after the native preset's main-thread notice.
            for (int n = 0; n < 25; ++n)
            { juce::Thread::sleep(20); juce::Timer::callPendingTimersSynchronously(); }
            check(label + " timer cannot overwrite newest displayed value", parameter->getValue() == expected);
            const bool prepared = active || graph.prepare(48000, 256).isEmpty();
            graph.running = true;
            juce::AudioBuffer<float> input(2, 256), output(2, 256);
            juce::FloatVectorOperations::fill(input.getWritePointer(0), .125f, 256);
            juce::FloatVectorOperations::fill(input.getWritePointer(1), -.25f, 256);
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
            bool exact = prepared && !graph.hasPluginFailure();
            for (int n = 0; n < 256; ++n)
                exact &= output.getSample(0, n) == .25f * expected
                    && output.getSample(1, n) == -.5f * expected;
            check(label + " actual graph PCM uses newest native gain", exact);
            graph.stop();
        }
        if (nativeEdit) for (int mode : {0, 1, 2, 3, 4})
        {
            ProcessGraph graph; graph.protection = false;
            graph.lanes[0]->slots.push_back(library.create(descriptions[0], 48000, 256));
            const bool prepared = graph.prepare(48000, 256).isEmpty();
            graph.running = true;
            juce::AudioBuffer<float> input(2, 256), output(2, 256);
            juce::FloatVectorOperations::fill(input.getWritePointer(0), .1f, 256);
            juce::FloatVectorOperations::fill(input.getWritePointer(1), .3f, 256);
            auto feed = [&](int blocks)
            { for (int i = 0; i < blocks; ++i) graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256); };
            const bool requested = prepared && graph.requestRmsMatch();
            feed(300);
            const bool applied = graph.applyRmsMatch();
            feed(8);
            check("CLAP baseline match applied before native notice " + juce::String(mode), requested && applied
                && std::abs(graph.rmsMatchReferenceTrimDb() + 6.0206f) < .001f);
            nativeEdit(mode == 4 ? 1 : mode, mode == 4 ? .5 : 1.0);
            feed(8);
            ProcessGraph::RmsMatch result;
            const bool invalid = mode == 1 || mode == 2;
            check("CLAP native notice match validity " + juce::String(mode), graph.readRmsMatch(result)
                && result.issue == (invalid ? ProcessGraph::RmsMatchIssue::changed : ProcessGraph::RmsMatchIssue::none)
                && std::abs(graph.rmsMatchReferenceTrimDb() - (invalid ? 0.0f : -6.0206f)) < .001f
                && std::abs(output.getSample(0, 255) - ((mode == 1 || mode == 2) ? .1f : .05f)) < 1e-5f);
            graph.referenceInput = true; feed(12);
            check("CLAP reference PCM follows valid match only " + juce::String(mode),
                std::abs(output.getSample(0, 255) - (invalid ? .1f : .05f)) < 1e-5f);
            graph.stop();
        }
        if (nativeEdit) for (int mode : {1, 2})
        {
            ProcessGraph graph; graph.protection = false;
            graph.lanes[0]->slots.push_back(library.create(descriptions[0], 48000, 256));
            const bool prepared = graph.prepare(48000, 256).isEmpty(); graph.running = true;
            juce::AudioBuffer<float> pcm(2, 256); pcm.clear();
            const bool requested = prepared && graph.requestRmsMatch();
            graph.process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, 256);
            nativeEdit(mode == 4 ? 1 : mode, mode == 4 ? .5 : 1.0);
            graph.process(pcm.getArrayOfReadPointers(), 2, pcm.getArrayOfWritePointers(), 2, 256);
            ProcessGraph::RmsMatch result;
            check("CLAP native notice invalidates in-progress capture " + juce::String(mode), requested
                && graph.readRmsMatch(result) && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph.applyRmsMatch());
            graph.stop();
        }
        if (nativeEdit)
        {
            auto readOnly = reinterpret_cast<void (*)(int)>(fixture.getFunction("AuraClapReadOnlyParameter"));
            check("CLAP readonly meter fixture available", readOnly != nullptr);
            if (readOnly)
            {
                readOnly(1);
                auto slot = library.create(descriptions[0], 48000, 256);
                readOnly(0);
                slot->processor->prepareToPlay(48000, 256);
                std::atomic<uint64_t> edits{0};
                auto observation = slot->processor.observeParameters(edits);
                juce::AudioBuffer<float> pcm(2, 256); pcm.clear(); juce::MidiBuffer midi;
                nativeEdit(1, .75);
                slot->processor->processBlock(pcm, midi);
                check("CLAP readonly output value updates cache without invalidating match", edits.load() == 0
                    && std::abs(slot->processor->getParameters()[0]->getValue() - .375f) < 1e-6f);
                slot->processor.reset();
            }
            ProcessGraph graph; graph.protection = false;
            graph.lanes[0]->slots.push_back(library.create(descriptions[0], 48000, 256));
            const bool prepared = graph.prepare(48000, 256).isEmpty(); graph.running = true;
            juce::AudioBuffer<float> pcm(2, 256); juce::FloatVectorOperations::fill(pcm.getWritePointer(0), .1f, 256);
            juce::FloatVectorOperations::fill(pcm.getWritePointer(1), .3f, 256);
            juce::AudioBuffer<float> out(2, 256);
            auto feed = [&] { graph.process(pcm.getArrayOfReadPointers(), 2, out.getArrayOfWritePointers(), 2, 256); };
            graph.requestRmsMatch(); int completedBlock = 0;
            while (completedBlock < 400 && graph.rmsMatchState() != ProcessGraph::RmsMatchState::completed)
            { feed(); ++completedBlock; }
            check("CLAP final capture block identified", prepared && completedBlock > 1 && completedBlock < 400 && graph.applyRmsMatch());
            graph.stop();
            for (int mode : {1, 2, 5})
            {
                graph.prepare(48000, 256); graph.running = true; graph.requestRmsMatch();
                for (int block = 1; block < completedBlock; ++block) feed();
                if (mode == 5)
                {
                    nativeEdit(1, 1.0); feed(); nativeEdit(1, .5); feed();
                }
                else { nativeEdit(mode, 1.0); feed(); }
                ProcessGraph::RmsMatch result;
                check("CLAP edit in completing block rejects stale match " + juce::String(mode), graph.readRmsMatch(result)
                    && result.issue == ProcessGraph::RmsMatchIssue::changed && !graph.applyRmsMatch()
                    && graph.rmsMatchReferenceTrimDb() == 0);
                graph.stop();
                // Reset the real plugin's gain while stopped, before the next prepare.
                nativeEdit(2, .5);
            }
        }
        runClapStateNoticeChecks(library, descriptions[0], fixture, check);
    }
#endif
    for (auto desc : descriptions)
    {
        ProcessGraph engine;
        engine.protection = false;
        auto slot = library.create(desc, 48000, 256);
        check(desc.name + " loads", slot->processor != nullptr);
        if (!slot->processor)
            continue;
        engine.lanes[0]->slots.push_back(std::move(slot));
        check(desc.name + " activates in graph", engine.prepare(48000, 256).isEmpty());
        juce::AudioBuffer<float> input(2, 256), output(2, 256);
        juce::FloatVectorOperations::fill(input.getWritePointer(0), 0.1f, 256);
        juce::FloatVectorOperations::fill(input.getWritePointer(1), 0.3f, 256);
        auto run = [&]
        { engine.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256); };
        run();
        const bool mono = desc.name.contains("Mono");
        const float expected = mono ? 0.1f : 0.05f;
        check(desc.name + " graph sample processing",
              std::abs(output.getSample(0, 0) - expected) < 1e-5f &&
                  std::abs(output.getSample(1, 0) - (mono ? 0.1f : 0.15f)) < 1e-5f);
        auto *p = engine.lanes[0]->slots[0]->processor.get();
        juce::AudioProcessorParameter *gainParameter = nullptr;
        for (auto *param : p->getParameters())
            if (param->getName(64).equalsIgnoreCase("Gain"))
                gainParameter = param;
        check(desc.name + " gain parameter identified by identity", gainParameter != nullptr);
        if (gainParameter)
        {
            gainParameter->setValueNotifyingHost(0.375f);
            run();
        }
        const float changedSample = output.getSample(0, 0);
        const float plain = desc.pluginFormatName == "CLAP" ? 0.75f : 0.375f;
        check(desc.name + " nondefault parameter applies before save",
              std::abs(changedSample - (mono ? 0.2f : 0.1f) * plain) < 1e-5f);
        engine.stop();
        auto state = engine.session();
        check(desc.name + " schema2 preserves format identity", session::version(state) == 2
            && state["lanes"][0]["slots"][0]["identity"]["format"].toString() == desc.pluginFormatName);
        {
            ProcessGraph graph; auto document = state.clone();
            auto record = document["lanes"][0]["slots"][0]; record.getDynamicObject()->setProperty("bypass",true);
            record.getDynamicObject()->setProperty("nodeGainDb",-4.25f);
            record.getDynamicObject()->setProperty("futureCopy","native copy extension");
            const bool opened = graph.loadSession(document,library).isEmpty() && !graph.hasMissing();
            const auto wires = graph.routingConnections(); const auto explicitError = graph.setRoutingConnections(wires);
            auto explicitDocument = graph.session(); explicitDocument["routing"].getDynamicObject()->setProperty("futureRouting","retain routing metadata");
            explicitDocument["routing"]["connections"][0].getDynamicObject()->setProperty("futureCable","retain cable metadata");
            const auto loadError = graph.loadSession(explicitDocument,library);
            const bool ready = opened && explicitError.isEmpty() && loadError.isEmpty() && !graph.lanes[0]->slots.empty();
            check(desc.name + " native copy fixture restores explicit connected source", ready);
            if (ready)
            {
            auto* original = graph.lanes[0]->slots[0].get(); const auto* processor = original->processor.get();
            const auto before = graph.session(); juce::String id;
            const auto copied = graph.duplicateSlot(0,0,0,library,&id); const auto after = graph.session();
            check(desc.name + " native single-machine copy restores independent nondefault state and preserves exact source and routing records", opened && explicitError.isEmpty() && loadError.isEmpty() && copied.isEmpty()
                && graph.lanes[0]->slots.size() == 2 && graph.lanes[0]->slots[0].get() == original && graph.lanes[0]->slots[0]->processor.get() == processor
                && graph.lanes[0]->slots[1]->processor.get() != processor && id != original->instanceId && graph.lanes[0]->slots[1]->instanceId == id
                && after["lanes"][0]["slots"][1]["state"] == before["lanes"][0]["slots"][0]["state"]
                && after["lanes"][0]["slots"][1]["futureCopy"].toString() == "native copy extension"
                && graph.lanes[0]->slots[1]->nodeGainDb == -4.25f && graph.lanes[0]->slots[1]->bypass
                && juce::JSON::toString(after["lanes"][0]["slots"][0]) == juce::JSON::toString(before["lanes"][0]["slots"][0])
                && juce::JSON::toString(after["routing"]) == juce::JSON::toString(before["routing"]) && graph.routingConnections() == wires);
            if (copied.isEmpty() && graph.lanes[0]->slots.size() == 2 && gainParameter)
            {
                juce::AudioProcessorParameter* copyGain = nullptr;
                for (auto* parameter : graph.lanes[0]->slots[1]->processor->getParameters()) if (parameter->getName(64).equalsIgnoreCase("Gain")) copyGain = parameter;
                const auto sourceState = after["lanes"][0]["slots"][0]["state"].toString();
                if (copyGain) copyGain->setValueNotifyingHost(.625f);
                check(desc.name + " copied native parameter edit leaves source opaque state untouched", copyGain
                    && graph.session()["lanes"][0]["slots"][0]["state"].toString() == sourceState
                    && std::abs(copyGain->getValue() - .625f) < 1e-5f);
            }
            }
        }
        if (desc.pluginFormatName == "LV2")
            check("LV2 identity uses full URI", state["lanes"][0]["slots"][0]["identity"]["kind"].toString() == "lv2-uri"
                && state["lanes"][0]["slots"][0]["identity"]["value"].toString() == desc.fileOrIdentifier);
        if (desc.pluginFormatName == "VST3")
        {
            check("VST3 session retains verified complete CID", state["lanes"][0]["slots"][0]["identity"]["kind"].toString() == "vst3-cid"
                && state["lanes"][0]["slots"][0]["identity"]["value"].toString() == desc.nativeId);
            auto wrong = state.clone(); auto& identity = wrong["lanes"][0]["slots"][0]["identity"];
            identity.getDynamicObject()->setProperty("value", desc.nativeId.startsWith("A") ? "B" + desc.nativeId.substring(1) : "A" + desc.nativeId.substring(1));
            ProcessGraph rejected;
            check("wrong VST3 CID never adopts processor and preserves saved state", rejected.loadSession(wrong, library).isEmpty()
                && rejected.hasMissing() && !rejected.lanes[0]->slots[0]->processor
                && rejected.lanes[0]->slots[0]->error.contains("CID changed")
                && rejected.session()["lanes"][0]["slots"][0]["state"] == state["lanes"][0]["slots"][0]["state"]);
            identity.getDynamicObject()->setProperty("value", "invalid");
            check("malformed VST3 CID is rejected before graph adoption", rejected.loadSession(wrong, library).contains("Invalid VST3"));
        }
        {
            auto lost = state.clone(); auto lostSlot = lost["lanes"][0]["slots"][0];
            lostSlot.getDynamicObject()->setProperty("futureRelink", "keep extension");
            lostSlot.getDynamicObject()->setProperty("bypass", true);
            lostSlot["identity"].getDynamicObject()->setProperty("futureIdentity", "keep identity extension");
            lostSlot["locator"].getDynamicObject()->setProperty("futureLocator", "keep locator extension");
            const auto absent = file.getParentDirectory().getChildFile("aura-absent-plugin").getFullPathName();
            if (desc.pluginFormatName == "LV2")
            {
                lostSlot.getDynamicObject()->setProperty("sourceBundle", absent);
                lostSlot["locator"].getDynamicObject()->setProperty("sourceBundle", absent);
            }
            else lostSlot["locator"].getDynamicObject()->setProperty("path", absent);
            ProcessGraph recovery; recovery.loadSession(lost, library);
            check(desc.name + " absent plugin enters recoverable missing slot", recovery.hasMissing() && ProcessGraph::canRelink(*recovery.lanes[0]->slots[0], desc));
            const auto before = juce::JSON::toString(recovery.session());
            if (desc.pluginFormatName == "LV2")
            {
                PluginLibrary uriOnly;
                check("LV2 relink requires imported bundle instead of global URI fallback", recovery.relinkSlot(0, 0, desc, uriOnly).contains("exact LV2 bundle")
                    && juce::JSON::toString(recovery.session()) == before);
            }
            if (desc.pluginFormatName == "VST3")
            {
                auto damaged = lost.clone(); juce::MemoryBlock bytes("not a JUCE VST3 state", 21);
                damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state", bytes.toBase64Encoding());
                ProcessGraph invalid; invalid.loadSession(damaged, library);
                const auto retained = juce::JSON::toString(invalid.session());
                check("VST3 relink rejects malformed saved envelope without replacing retained state", invalid.relinkSlot(0, 0, desc, library).contains("Invalid saved VST3")
                    && juce::JSON::toString(invalid.session()) == retained && invalid.hasMissing());
            }
            auto other = desc; other.nativeId = "different native identity";
            if (desc.pluginFormatName == "LV2") other.fileOrIdentifier = "urn:aura:wrong-plugin";
            check(desc.name + " wrong relink identity retains exact missing document", recovery.relinkSlot(0, 0, other, library).isNotEmpty()
                && juce::JSON::toString(recovery.session()) == before);
            auto unavailable = desc;
            if (desc.pluginFormatName != "LV2") unavailable.fileOrIdentifier = absent;
            if (desc.pluginFormatName != "LV2")
                check(desc.name + " unavailable relink preserves original missing slot", recovery.relinkSlot(0, 0, unavailable, library).isNotEmpty()
                    && juce::JSON::toString(recovery.session()) == before);
            recovery.lanes[0]->slots.push_back(library.builtin("Trim"));
            const auto* neighbour = recovery.lanes[0]->slots[1]->processor.get();
            const auto linked = recovery.relinkSlot(0, 0, desc, library);
            auto saved = recovery.session(); auto savedSlot = saved["lanes"][0]["slots"][0];
            check(desc.name + " explicit native relink restores state and retains adjacent instance", linked.isEmpty() && !recovery.hasMissing()
                && recovery.lanes[0]->slots[1]->processor.get() == neighbour
                && savedSlot["state"] == state["lanes"][0]["slots"][0]["state"]
                && bool(savedSlot["bypass"])
                && savedSlot["identity"]["futureIdentity"].toString() == "keep identity extension"
                && savedSlot["futureRelink"].toString() == "keep extension"
                && savedSlot["locator"]["futureLocator"].toString() == "keep locator extension");
            recovery.lanes[0]->slots[0]->bypass = false;
            recovery.prepare(48000, 256);
            recovery.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
            check(desc.name + " relinked plugin renders saved nondefault gain", std::abs(output.getSample(0, 0) - changedSample) < 1e-5f);
            recovery.stop();
        }
        auto foreign = state.clone(); foreign["lanes"][0]["slots"][0]["locator"].getDynamicObject()->setProperty("platform", "foreign-test-platform");
        ProcessGraph foreignGraph;
        check(desc.name + " foreign binding stays missing without construction", foreignGraph.loadSession(foreign, library).isEmpty()
            && foreignGraph.hasMissing() && foreignGraph.prepare(48000, 256).isNotEmpty()
            && foreignGraph.session()["lanes"][0]["slots"][0]["state"].toString() == state["lanes"][0]["slots"][0]["state"].toString());
        auto wrongIsa = state.clone(); wrongIsa["lanes"][0]["slots"][0]["locator"].getDynamicObject()->setProperty("architecture", "foreign-test-isa");
        check(desc.name + " incompatible ISA is independently blocked", foreignGraph.loadSession(wrongIsa, library).isEmpty()
            && foreignGraph.hasMissing() && foreignGraph.prepare(48000, 256).isNotEmpty());
        auto futureMetadata = foreign.clone();
        futureMetadata["lanes"][0]["slots"][0]["identity"].getDynamicObject()->setProperty("futureIdentity", "identity-extension");
        futureMetadata["lanes"][0]["slots"][0]["locator"].getDynamicObject()->setProperty("futureLocator", "locator-extension");
        for (int iteration = 0; iteration < 3; ++iteration)
        {
            check(desc.name + " missing identity/locator extensions round trip " + juce::String(iteration),
                foreignGraph.loadSession(futureMetadata, library).isEmpty() && foreignGraph.hasMissing());
            futureMetadata = foreignGraph.session();
            check(desc.name + " deep identity/locator fields retained " + juce::String(iteration),
                futureMetadata["lanes"][0]["slots"][0]["identity"]["futureIdentity"].toString() == "identity-extension"
                && futureMetadata["lanes"][0]["slots"][0]["locator"]["futureLocator"].toString() == "locator-extension");
        }
        ProcessGraph restored;
        check(desc.name + " graph persistence loads",
              restored.loadSession(state, library).isEmpty() && !restored.hasMissing());
        restored.prepare(48000, 256);
        restored.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        check(desc.name + " nondefault parameter persists",
              std::abs(output.getSample(0, 0) - (mono ? 0.2f : 0.1f) * plain) < 1e-5f);
        restored.stop();
        if (desc.pluginFormatName == "CLAP")
        {
            static_assert(noexcept(engine.hasPluginFailure()));
            check(desc.name + " healthy audio failure predicate is false", !engine.hasPluginFailure());
            auto broken = juce::JSON::parse(juce::JSON::toString(state));
            juce::MemoryBlock bad;
            bad.setSize(4, true);
            broken["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state", bad.toBase64Encoding());
            ProcessGraph invalid;
            check(desc.name + " rejected plugin state stays unavailable",
                  invalid.loadSession(broken, library).isEmpty() && invalid.hasMissing() &&
                      invalid.prepare(48000, 256).isNotEmpty());
            auto preserved = invalid.session();
            check(desc.name + " rejected state preserved for recovery",
                  preserved["lanes"][0]["slots"][0]["state"].toString() == bad.toBase64Encoding());
            engine.prepare(48000, 256);
            if (gainParameter)
                gainParameter->setValueNotifyingHost(0.99f);
            run();
            check(desc.name + " process error surfaced to owner",
                  engine.hasPluginFailure() && engine.pluginFailure() == "CLAP audio processing or topology failed"
                  && output.getMagnitude(0, 256) == 0);
            engine.stop();
        }
    }
    auto *object = new juce::DynamicObject();
    object->setProperty("suite", "hosted graph fixtures");
    object->setProperty("count", checks.size());
    object->setProperty("failed", failed);
    object->setProperty("cases", juce::var(checks));
    return juce::var(object);
}
} // namespace aura
