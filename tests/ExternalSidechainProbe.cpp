#include "audio/PluginLibrary.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <cmath>
#include <cstring>
#include <iostream>

// Offline qualification of an installed provider through the production graph.
// No audio-device module, editor, default-output mutation or provider installation.
int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI runtime;
    if (argc != 3 && argc != 4) return 2;
    const juce::File source(juce::String::fromUTF8(argv[1])), destination(juce::String::fromUTF8(argv[2]));
    if (!source.existsAsFile() || destination.exists() || destination.createDirectory().failed()) return 3;
    auto* report = new juce::DynamicObject(); const juce::var result(report);
    report->setProperty("audioDevicesOpened", false);
    const auto finish = [&](int code, const juce::String& error)
    {
        report->setProperty("error", error); report->setProperty("exitCode", code);
        const bool written = destination.getChildFile("report.json").replaceWithText(juce::JSON::toString(result));
        std::cout << juce::JSON::toString(result) << std::endl;
        return written ? code : 20;
    };
    aura::PluginLibrary library; aura::ProcessGraph original;
    auto error = original.loadSession(juce::JSON::parse(source), library);
    if (error.isNotEmpty()) return finish(4, error);
    int selectedLane = -2, selectedSlot = -1;
    for (int lane = -1; lane < int(original.lanes.size()); ++lane)
    {
        auto& value = lane < 0 ? original.master : *original.lanes[size_t(lane)];
        for (size_t slot = 0; slot < value.slots.size(); ++slot)
            if (original.canExternalSidechain(lane, slot))
            { selectedLane = lane; selectedSlot = int(slot); break; }
        if (selectedSlot >= 0) break;
    }
    if (selectedSlot < 0) return finish(5, "No declared stereo VST3 detector input in source scene.");
    error = original.setExternalSidechain(selectedLane, size_t(selectedSlot), true);
    if (error.isNotEmpty()) return finish(6, error);
    auto& slot = *(selectedLane < 0 ? original.master : *original.lanes[size_t(selectedLane)]).slots[size_t(selectedSlot)];
    report->setProperty("plugin", slot.description.name);
    report->setProperty("inputChannels", slot.processor->getTotalNumInputChannels());
    report->setProperty("outputChannels", slot.processor->getTotalNumOutputChannels());
    juce::Array<juce::var> parameters;
    for (auto* parameter : slot.processor->getParameters())
    {
        auto* item = new juce::DynamicObject();
        auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*>(parameter);
        item->setProperty("id", hosted ? hosted->getParameterID() : juce::String());
        item->setProperty("name", parameter->getName(256)); item->setProperty("value", parameter->getValue());
        item->setProperty("text", parameter->getCurrentValueAsText()); parameters.add(juce::var(item));
    }
    report->setProperty("parameters", parameters);
    auto saved = original.session(&error);
    if (error.isNotEmpty()) return finish(7, error);
    if (!destination.getChildFile("enabled.aura").replaceWithText(juce::JSON::toString(saved))) return finish(8, "Cannot retain enabled scene.");
    if (argc == 3) return finish(0, {}); // Inspection only; no DSP qualification.
    const auto settings = juce::JSON::parse(juce::File(juce::String::fromUTF8(argv[3])));
    const auto nativeDetector = settings["nativeDetectorChannels"];
    // Explicit diagnostic request only. Ordinary plugin creation keeps its
    // declared shape; a refusal never falls back to a different native bus.
    if (!nativeDetector.isVoid() && (!nativeDetector.isInt() || int(nativeDetector) != 1))
        return finish(9, "Only an explicit mono native detector request is supported.");
    report->setProperty("requestedNativeDetectorChannels", nativeDetector);
    const auto* edits = settings["parameters"].getArray();
    if (!edits || edits->size() > 128) return finish(9, "Expected bounded explicit parameter settings.");
    const auto selected = selectedLane < 0 ? saved["master"]["slots"][selectedSlot] : saved["lanes"][selectedLane]["slots"][selectedSlot];
    aura::ProcessGraph empty;
    auto minimal = empty.session(&error);
    if (error.isNotEmpty()) return finish(10, error);
    minimal["lanes"][0].getDynamicObject()->setProperty("slots", juce::var(juce::Array<juce::var>{selected}));
    minimal.getDynamicObject()->setProperty("requiredFeatures", juce::var(juce::Array<juce::var>{"external-sidechain-v1"}));
    minimal["master"].getDynamicObject()->setProperty("gainDb", -20.0);
    constexpr int frames = 48000 * 6, block = 256;
    std::array<juce::AudioBuffer<float>, 2> rendered;
    juce::Array<juce::var> runs;
    for (int run = 0; run < 2; ++run)
    {
        aura::ProcessGraph graph;
        error = graph.loadSession(minimal, library);
        if (error.isNotEmpty() || !graph.lanes[0]->slots[0]->processor) return finish(11, error.isNotEmpty() ? error : graph.lanes[0]->slots[0]->error);
        auto& effect = *graph.lanes[0]->slots[0];
        const int defaultInputs = effect.processor->getTotalNumInputChannels();
        if (!nativeDetector.isVoid())
        {
            auto layout = effect.processor->getBusesLayout();
            if (layout.inputBuses.size() < 2) return finish(13, "No declared native detector bus.");
            layout.inputBuses.getReference(1) = juce::AudioChannelSet::mono();
            if (!effect.processor->setBusesLayout(layout) || !aura::PluginLibrary::validAudioLayout(*effect.processor, true)
                || effect.processor->getTotalNumInputChannels() != 3)
                return finish(13, "Provider refused the explicit mono native detector layout; no fallback or PCM run.");
        }
        for (const auto& edit : *edits)
        {
            if (!edit["id"].isString() || !edit["value"].isDouble() || !std::isfinite(double(edit["value"]))
                || double(edit["value"]) < 0 || double(edit["value"]) > 1) return finish(12, "Invalid explicit parameter edit.");
            juce::HostedAudioProcessorParameter* found = nullptr;
            for (auto* parameter : effect.processor->getParameters())
                if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*>(parameter); hosted && hosted->getParameterID() == edit["id"].toString()) found = hosted;
            if (!found) return finish(12, "Unknown parameter ID.");
            found->setValueNotifyingHost(float(edit["value"]));
            if (std::abs(found->getValue() - float(edit["value"])) > 1e-4f) return finish(12, "Provider did not retain requested parameter.");
        }
        std::vector<aura::ProcessGraph::RouteConnection> routes;
        // Distinct source channels are intentional: L carries fixed main,
        // R carries the key. Each is duplicated only into its own stereo bus.
        for (int channel = 0; channel < 2; ++channel)
        {
            routes.push_back({"INPUT", 0, effect.instanceId, channel, 0});
            routes.push_back({"INPUT", 1, effect.instanceId, channel, 1});
            routes.push_back({effect.instanceId, channel, "OUTPUT", channel, 0});
        }
        if ((error = graph.setRoutingConnections(routes)).isNotEmpty()
            || (error = graph.prepare(48000, block)).isNotEmpty()) return finish(13, error);
        if (!nativeDetector.isVoid() && effect.processor->getTotalNumInputChannels() != 3)
            return finish(13, "Provider changed the explicitly requested mono detector during preparation; no PCM run.");
        const auto parameterReadings = [&]
        {
            juce::Array<juce::var> readings;
            for (const auto& edit : *edits)
                for (auto* parameter : effect.processor->getParameters())
                    if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*>(parameter); hosted && hosted->getParameterID() == edit["id"].toString())
                    {
                        auto* item = new juce::DynamicObject(); item->setProperty("id", hosted->getParameterID());
                        item->setProperty("value", hosted->getValue());
                        item->setProperty("text", hosted->getCurrentValueAsText()); readings.add(juce::var(item));
                    }
            return juce::var(readings);
        };
        const auto afterPrepare = parameterReadings();
        rendered[size_t(run)].setSize(2, frames);
        juce::AudioBuffer<float> input(2, block), output(2, block);
        bool finite = true;
        for (int offset = 0; offset < frames; offset += block)
        {
            const int count = juce::jmin(block, frames - offset);
            for (int n = 0; n < count; ++n)
            {
                const double phase = juce::MathConstants<double>::twoPi * double(offset + n) / 48000;
                const float main = float(.03125 * std::sin(phase * 1000));
                input.setSample(0, n, main); input.setSample(1, n, run ? main * 8.0f : 0.0f);
            }
            graph.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, count);
            for (int channel = 0; channel < 2; ++channel)
            {
                rendered[size_t(run)].copyFrom(channel, offset, output, channel, 0, count);
                for (int n = 0; n < count; ++n) finite &= std::isfinite(output.getSample(channel, n));
            }
        }
        auto* record = new juce::DynamicObject(); record->setProperty("keyPresent", run != 0);
        record->setProperty("defaultEnabledInputChannels", defaultInputs);
        record->setProperty("actualInputChannels", effect.processor->getTotalNumInputChannels());
        record->setProperty("actualOutputChannels", effect.processor->getTotalNumOutputChannels());
        record->setProperty("finite", finite); record->setProperty("pdc", graph.pdcLatency);
        record->setProperty("actualParametersAfterPrepare", afterPrepare);
        record->setProperty("actualParametersAfterProcess", parameterReadings());
        record->setProperty("repreparePending", graph.needsReprepare()); record->setProperty("pluginError", graph.pluginFailure());
        record->setProperty("rmsLeftLastThreeSeconds", rendered[size_t(run)].getRMSLevel(0, frames / 2, frames / 2));
        runs.add(juce::var(record));
        graph.release();
        auto stream = destination.getChildFile(run ? "key-present.wav" : "key-silent.wav").createOutputStream();
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatWriter> writer(stream ? wav.createWriterFor(stream.release(), 48000, 2, 32, {}, 0) : nullptr);
        if (!finite || !writer || !writer->writeFromAudioSampleBuffer(rendered[size_t(run)], 0, frames)) return finish(14, "Invalid PCM or output write failed.");
    }
    double squared = 0, maximum = 0;
    for (int channel = 0; channel < 2; ++channel) for (int n = frames / 2; n < frames; ++n)
    {
        const double difference = double(rendered[0].getSample(channel, n)) - rendered[1].getSample(channel, n);
        squared += difference * difference; maximum = juce::jmax(maximum, std::abs(difference));
    }
    report->setProperty("runs", runs); report->setProperty("differenceRmsLastThreeSeconds", std::sqrt(squared / frames));
    report->setProperty("differenceMaxLastThreeSeconds", maximum);
    uint64_t different = 0;
    for (int channel = 0; channel < 2; ++channel) for (int n = 0; n < frames; ++n)
        different += std::memcmp(rendered[0].getReadPointer(channel) + n,
            rendered[1].getReadPointer(channel) + n, sizeof(float)) != 0;
    report->setProperty("differentFloatSamplesFullSixSeconds", juce::int64(different));
    report->setProperty("requestedParameters", settings["parameters"].clone());
    report->setProperty("scope", "Two fresh production graphs, fixed main versus silent/present stereo key; digital offline observation, not hardware, timing or all-plugin qualification.");
    return finish(0, {});
}
