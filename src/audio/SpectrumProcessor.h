#pragma once
#include "Processors.h"
#include "SpectrumTap.h"
#include <array>
#include <optional>

namespace aura
{
// The editor and its temporary reference use the same fixed Hann FFT contract.
// These are sinusoid peak dBFS/bin readings, not averaged noise-band power.
struct SpectrumReference
{
    static constexpr int fftSize = 4096, bins = fftSize / 2 + 1;
    using Levels = std::array<std::array<float, bins>, 2>;
    Levels levels{};
    double sampleRate = 0;
};

// An inline observation machine: exact PCM/MIDI pass-through and zero latency.
// FFT/windowing/drawing belong entirely to its message-thread editor.
class SpectrumProcessor final : public EffectBase
{
public:
    const juce::String getName() const override { return "Spectrum Analyzer"; }
    void prepareToPlay(double rate, int frames) override;
    void releaseResources() override;
    void reset() override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;
    bool beginObservation() noexcept { return tap.beginObservation(); }
    void endObservation() noexcept { tap.endObservation(); }
    SpectrumReadResult readObservation(float* left, float* right, std::size_t capacity) noexcept
    { return tap.readObservation(left, right, capacity); }
    double observationSampleRate() const noexcept { return tap.sampleRate(); }
    std::uint64_t observationRevision() const noexcept { return tap.lifecycleRevision(); }
    bool isPrepared() const noexcept { return observationSampleRate() > 0; }
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    bool stateWasAccepted() const noexcept { return accepted; }
    bool stateSaveSucceeded() const noexcept { return saved; }
    // Message-thread-only, including when an editor is closed. No lifecycle or
    // audio callback reads/writes this cache, and SPA1 never serializes it.
    const SpectrumReference* spectrumReference() const noexcept
    { return reference ? &*reference : nullptr; }
    std::uint64_t spectrumReferenceRevision() const noexcept { return referenceRevision; }
    bool rememberSpectrumReference(const SpectrumReference&) noexcept;
    void clearSpectrumReference() noexcept { if (reference) { reference.reset(); ++referenceRevision; } }
private:
    // SPA1 format version and reserved zero bytes; no transient observations.
    static constexpr std::array<std::uint8_t, 8> state{'S','P','A','1',0,0,0,0};
    SpectrumTap tap;
    std::optional<SpectrumReference> reference;
    std::uint64_t referenceRevision = 0;
    bool accepted = true, saved = false;
};
}
