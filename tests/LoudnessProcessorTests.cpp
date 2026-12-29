#include "audio/LoudnessProcessor.h"
#include "audio/PluginLibrary.h"
#include <cstring>
#include <limits>

namespace aura {
juce::var runLoudnessProcessorTests() {
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](juce::String name, bool pass) { auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", pass); cases.add(juce::var(row)); failed += !pass; };
    PluginLibrary library;
    for (int rate : internalProcessingSampleRates) {
        const auto label = juce::String(rate);
        auto slot = library.builtin("loudness-meter");
        auto* meter = slot ? dynamic_cast<LoudnessProcessor*>(slot->processor.get()) : nullptr;
        check(label + " registry creates measurement machine", meter != nullptr); if (!meter) continue;
        meter->prepareToPlay(rate, 257);
        juce::AudioBuffer<float> audio(2, 257), original(2, 257); juce::MidiBuffer midi;
        for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 257; ++i)
            audio.setSample(ch, i, i % 23 == 0 ? -0.0f : float((i * 13 + ch * 7) % 101 - 50) / 53);
        audio.setSample(0, 3, std::numeric_limits<float>::quiet_NaN());
        audio.setSample(1, 5, std::numeric_limits<float>::infinity());
        original.makeCopyOf(audio); midi.addEvent(juce::MidiMessage::noteOn(1, 60, uint8_t(1)), 1); const int midiBytes = midi.getNumEvents();
        meter->processBlock(audio, midi);
        check(label + " PCM bytes including nonfinite and negative zero pass unchanged", std::memcmp(audio.getReadPointer(0), original.getReadPointer(0), 257 * sizeof(float)) == 0 && std::memcmp(audio.getReadPointer(1), original.getReadPointer(1), 257 * sizeof(float)) == 0 && midi.getNumEvents() == midiBytes);
        check(label + " zero latency and prepared instance", meter->isPrepared() && meter->getLatencySamples() == 0);
        juce::MemoryBlock state, measured; meter->getStateInformation(state);
        meter->reset(); audio.clear();
        for (int remaining = rate * 3; remaining > 0;) { const int count = std::min(remaining, 257); audio.setSize(2, count); audio.clear(); meter->processBlock(audio, midi); remaining -= count; }
        LoudnessObservation observed;
        check(label + " actual adapter produces complete silent 3s observation", meter->readObservation(observed) && observed.frames == uint64_t(rate) * 3 && observed.shortTermReady && observed.shortTermValid && std::isinf(observed.shortTermLufs) && observed.shortTermLufs < 0);
        check(label + " integrated observation uses the actual adapter", observed.integratedReady && observed.integratedValid
              && std::isinf(observed.integratedLufs) && observed.integratedLufs < 0);
        const auto oldEpoch = observed.resetGeneration;
        meter->requestMeasurementReset(); meter->requestMeasurementReset();
        check(label + " GUI reset requests leave audio-owned history untouched until a block",
              meter->readObservation(observed) && observed.resetGeneration == oldEpoch && observed.shortTermReady
              && meter->measurementResetGeneration() != observed.resetGeneration);
        original.makeCopyOf(audio); const int oldMidi = midi.getNumEvents(); meter->processBlock(audio, midi);
        check(label + " next block acknowledges coalesced reset and keeps PCM/MIDI",
              meter->readObservation(observed) && observed.resetGeneration == meter->measurementResetGeneration()
              && observed.frames == 0 && !observed.integratedReady && !observed.shortTermReady
              && midi.getNumEvents() == oldMidi
              && std::memcmp(audio.getReadPointer(0), original.getReadPointer(0), size_t(audio.getNumSamples()) * sizeof(float)) == 0
              && std::memcmp(audio.getReadPointer(1), original.getReadPointer(1), size_t(audio.getNumSamples()) * sizeof(float)) == 0);
        meter->getStateInformation(measured); check(label + " measurement history excluded from saved identity", state == measured && state.getSize() == 8);
        meter->releaseResources(); check(label + " release clears meters", !meter->isPrepared() && meter->readObservation(observed) && observed.frames == 0 && !observed.shortTermReady);
    }
    ProcessGraph graph; graph.protection = false; graph.master.slots.push_back(library.builtin("loudness-meter"));
    juce::String error; auto saved = graph.session(&error); ProcessGraph reopened;
    check("normal session reload and zero PDC", error.isEmpty() && reopened.loadSession(saved, library).isEmpty() && reopened.prepare(48000, 256).isEmpty() && reopened.pdcLatency == 0 && dynamic_cast<LoudnessProcessor*>(reopened.master.slots[0]->processor.get()));
    reopened.stop(); auto bad = saved.clone(); bad["master"]["slots"][0].getDynamicObject()->setProperty("state", juce::MemoryBlock{}.toBase64Encoding()); ProcessGraph missing;
    check("malformed saved state retained with missing machine", missing.loadSession(bad, library).isEmpty() && !missing.master.slots[0]->processor && missing.master.slots[0]->error.contains("restore failed") && missing.session()["master"]["slots"][0]["state"] == bad["master"]["slots"][0]["state"]);
    auto* result = new juce::DynamicObject(); result->setProperty("count", cases.size()); result->setProperty("failed", failed); result->setProperty("cases", juce::var(cases)); return juce::var(result);
}
}
