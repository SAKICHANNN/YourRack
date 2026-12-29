#include "SpectrumProcessor.h"
#include "ui/SpectrumEditor.h"
#include <cmath>
#include <cstring>

namespace aura
{
void SpectrumProcessor::prepareToPlay(double rate, int frames)
{
    // Host lifecycle owns the stopped producer. Invalid admission only disables
    // observation; it never clears or modifies an audio buffer.
    tap.prepare(frames > 0 ? rate : 0);
}
void SpectrumProcessor::releaseResources() { tap.release(); }
void SpectrumProcessor::reset() { tap.reset(); }
void SpectrumProcessor::processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&)
{
    if (audio.getNumChannels() == 2)
        tap.process(audio.getReadPointer(0), audio.getReadPointer(1), std::size_t(audio.getNumSamples()));
}
juce::AudioProcessorEditor* SpectrumProcessor::createEditor() { return new SpectrumEditor(*this); }
bool SpectrumProcessor::rememberSpectrumReference(const SpectrumReference& next) noexcept
{
    if (!supportedInternalProcessingSampleRate(next.sampleRate)) return false;
    bool hasSignal = false;
    for (const auto& channel : next.levels) for (float db : channel)
    {
        if (std::isfinite(db)) hasSignal = true;
        else if (!(std::isinf(db) && db < 0)) return false;
    }
    if (!hasSignal) return false; // Preserve an existing reference on refusal.
    reference = next;
    ++referenceRevision;
    return true;
}
void SpectrumProcessor::getStateInformation(juce::MemoryBlock& block)
{
    saved = false;
    block.replaceAll(state.data(), state.size());
    saved = true;
}
void SpectrumProcessor::setStateInformation(const void* bytes, int size)
{
    accepted = bytes && size == int(state.size()) && std::memcmp(bytes, state.data(), state.size()) == 0;
}
}
