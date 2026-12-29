#pragma once
#include "AudioPeakEnvelope.h"
#include "Processors.h"
#include "MidSideKernel.h"
#include "SampleRates.h"
#include <array>
#include <atomic>
#include <cstring>

namespace aura {
// Fixed-operation stereo utility; mode is part of the factory identity and
// cannot change under a live cable. No audible history, latency or parameters.
class MidSideProcessor final : public EffectBase {
public:
    using MatrixPeaks = std::array<float, 4>;
    static_assert(std::atomic<bool>::is_always_lock_free && std::atomic<double>::is_always_lock_free);
    explicit MidSideProcessor(MidSideMode requested) : operation(requested) {}
    const juce::String getName() const override {
        return operation == MidSideMode::encode ? "Mid/Side Encoder" : "Mid/Side Decoder";
    }
    MidSideMode mode() const noexcept { return operation; }
    void prepareToPlay(double rate, int frames) override {
        releaseResources();
        if (accepted && frames > 0 && MidSideKernel::valid(operation) && supportedInternalProcessingSampleRate(rate)) {
            fault.store(false, std::memory_order_relaxed);
            preparedRate.store(rate, std::memory_order_release);
        }
    }
    void releaseResources() override {
        preparedRate.store(0, std::memory_order_release);
        reset();
    }
    void reset() override { // An audio fault still requires fresh preparation.
        meterCompletedAt.store(0, std::memory_order_release);
        for (auto& peak : meterPeaks) peak.reset();
    }
    bool isPrepared() const noexcept { return preparedRate.load(std::memory_order_acquire) > 0; }
    bool processingFailed() const noexcept { return fault.load(std::memory_order_acquire); }
    void attachMatrixDisplay() noexcept { meterDisplays.fetch_add(1, std::memory_order_relaxed); }
    void detachMatrixDisplay() noexcept { meterDisplays.fetch_sub(1, std::memory_order_relaxed); }
    // Matrix input 1/2, then matrix output 1/2. Musical peaks are held only
    // for display. Negative values indicate that there is no current block.
    MatrixPeaks matrixDisplayPeaks() const noexcept {
        const auto completed = meterCompletedAt.load(std::memory_order_acquire);
        const auto now = juce::Time::getHighResolutionTicks();
        if (completed <= 0 || now < completed
            || juce::Time::highResolutionTicksToSeconds(now - completed) > .35)
            return {-1.f, -1.f, -1.f, -1.f};
        return {meterPeaks[0].load(), meterPeaks[1].load(), meterPeaks[2].load(), meterPeaks[3].load()};
    }
    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override {
        juce::ScopedNoDenormals noDenormals;
        const double rate = preparedRate.load(std::memory_order_acquire);
        if (rate <= 0 || processingFailed() || audio.getNumChannels() != 2) {
            audio.clear(); reset(); fault.store(true, std::memory_order_release); return;
        }
        const int frames = audio.getNumSamples();
        if (frames == 0) return;
        const bool metering = meterDisplays.load(std::memory_order_relaxed) > 0;
        const float input1 = metering ? audio.getMagnitude(0, 0, frames) : 0.f;
        const float input2 = metering ? audio.getMagnitude(1, 0, frames) : 0.f;
        if (!MidSideKernel::process(operation, audio.getWritePointer(0), audio.getWritePointer(1), std::size_t(frames))) {
            audio.clear(); reset(); fault.store(true, std::memory_order_release); return;
        }
        if (!metering) {
            if (meterCompletedAt.load(std::memory_order_relaxed) != 0) reset();
            return;
        }
        const float release = AudioPeakEnvelope::releaseFactor(frames, rate);
        meterPeaks[0].update(input1, release);
        meterPeaks[1].update(input2, release);
        meterPeaks[2].update(audio.getMagnitude(0, 0, frames), release);
        meterPeaks[3].update(audio.getMagnitude(1, 0, frames), release);
        meterCompletedAt.store(juce::Time::getHighResolutionTicks(), std::memory_order_release);
    }
    void getStateInformation(juce::MemoryBlock& block) override {
        block.reset(); saved = false;
        if (!accepted || !MidSideKernel::valid(operation)) return;
        const auto bytes = state(); block.replaceAll(bytes.data(), bytes.size()); saved = true;
    }
    void setStateInformation(const void* data, int size) override {
        const auto expected = state();
        accepted = MidSideKernel::valid(operation) && data && size == int(expected.size())
            && std::memcmp(data, expected.data(), expected.size()) == 0;
    }
    bool stateWasAccepted() const noexcept { return accepted; }
    bool stateSaveSucceeded() const noexcept { return saved; }
private:
    std::array<uint8_t, 8> state() const noexcept { return {'M','S','X','1',uint8_t(operation),0,0,0}; }
    const MidSideMode operation;
    std::atomic<double> preparedRate{0};
    std::atomic<bool> fault{false};
    std::atomic<int> meterDisplays{0};
    std::array<AudioPeakEnvelope, 4> meterPeaks;
    std::atomic<juce::int64> meterCompletedAt{0};
    bool accepted = true, saved = false;
};
}
