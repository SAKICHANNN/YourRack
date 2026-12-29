#pragma once
#include "Processors.h"
#include "LoudnessMeter.h"
#include <atomic>
#include <array>
#include <cstring>

namespace aura {
// A measurement insertion point. PCM and MIDI are never rewritten; the
// K-weighting filters affect only the meter, never the audible signal.
class LoudnessProcessor final : public EffectBase {
public:
    const juce::String getName() const override { return "Loudness Meter"; }
    void prepareToPlay(double rate, int frames) override {
        releaseResources();
        if (frames > 0 && meter.prepare(rate)) { reset(); preparedRate.store(rate); }
    }
    void releaseResources() override { preparedRate.store(0); meter.release(); }
    void reset() override {
        appliedReset = requestedReset.load(std::memory_order_acquire);
        meter.reset(appliedReset);
    }
    // Message owner requests only; audio consumes/coalesces at block start.
    void requestMeasurementReset() noexcept { requestedReset.fetch_add(1, std::memory_order_acq_rel); }
    uint64_t measurementResetGeneration() const noexcept { return requestedReset.load(std::memory_order_acquire); }
    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override {
        juce::ScopedNoDenormals noDenormals;
        const auto requested = requestedReset.load(std::memory_order_acquire);
        if (requested != appliedReset) { meter.reset(requested); appliedReset = requested; }
        if (audio.getNumChannels() == 2)
            meter.process(audio.getReadPointer(0), audio.getReadPointer(1), size_t(audio.getNumSamples()));
    }
    bool isPrepared() const noexcept { return preparedRate.load() > 0; }
    bool readObservation(LoudnessObservation& value) const noexcept { return meter.read(value); }
    // This machine has no sound settings. Session state records its identity;
    // transient observations and playback history are intentionally not saved.
    void getStateInformation(juce::MemoryBlock& block) override { block.replaceAll(state.data(), state.size()); }
    void setStateInformation(const void* bytes, int size) override {
        accepted = bytes && size == int(state.size()) && std::memcmp(bytes, state.data(), state.size()) == 0;
    }
    bool stateWasAccepted() const noexcept { return accepted; }
private:
    static constexpr std::array<uint8_t, 8> state{'L','M','0','1',0,0,0,0};
    LoudnessMeter meter;
    std::atomic<double> preparedRate{0};
    std::atomic<uint64_t> requestedReset{0};
    uint64_t appliedReset = 0;
    bool accepted = true;
};
}
