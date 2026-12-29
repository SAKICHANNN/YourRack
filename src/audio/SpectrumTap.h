#pragma once
#include "SampleRates.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace aura
{
struct SpectrumReadResult
{
    std::size_t frames = 0;
    bool gap = false; // Clear the editor's FFT history before using these frames.
    std::uint64_t generation = 0; // Reader revision: changes on reopen/lifecycle.
    double sampleRate = 0; // Actual processing rate; zero means unprepared.
    std::uint64_t lifecycleRevision = 0; // Exact stopped-producer lifecycle for these samples.
};

// Passive, fixed-capacity SPSC PCM transport. One audio producer; begin/read/end
// are serialized on one observer thread. A second editor must not read or end
// observation if its beginObservation() failed. prepare/release/reset require
// the audio producer to be stopped, but can coexist with the observer thread.
// Destroy only after both owners stop. No FIFO positions are ever reset.
class SpectrumTap
{
public:
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<double>::is_always_lock_free);
    static constexpr std::size_t capacityFrames = 131072;
    static constexpr std::size_t maxReadFrames = 32768;
    static_assert(capacityFrames >= internalProcessingSampleRates.back() / 3);

    SpectrumTap() : queue(new Frame[capacityFrames]{}) {}
    SpectrumTap(const SpectrumTap&) = delete;
    SpectrumTap& operator=(const SpectrumTap&) = delete;

    bool prepare(double rate) noexcept
    {
        const bool valid = supportedInternalProcessingSampleRate(rate);
        publishRate(valid ? rate : 0);
        return valid;
    }
    void release() noexcept { publishRate(0); }
    void reset() noexcept { publishRate(preparedRate.load(std::memory_order_acquire)); }
    double sampleRate() const noexcept { return preparedRate.load(std::memory_order_acquire); }
    std::uint64_t lifecycleRevision() const noexcept { return streamRevision.load(std::memory_order_acquire); }

    bool beginObservation() noexcept
    {
        std::uint64_t expected = 0;
        const auto token = ++nextObserver; // Observer thread only; zero is inactive.
        if (!activeObserver.compare_exchange_strong(expected, token,
                std::memory_order_acq_rel, std::memory_order_acquire)) return false;
        observerToken = token;
        // Discard previously published frames as the sole consumer. A callback
        // already in flight can still publish its old token; read rejects it.
        readPosition.store(writePosition.load(std::memory_order_acquire), std::memory_order_release);
        readerStream = 0;
        readerDrops = dropRevision.load(std::memory_order_acquire);
        haveSequence = false;
        pendingGap = true;
        ++readerGeneration;
        return true;
    }
    void endObservation() noexcept
    {
        activeObserver.store(0, std::memory_order_release);
        observerToken = 0;
        haveSequence = false;
        pendingGap = true;
    }

    // Audio owner only. Copies sample bits; never changes, filters or sanitizes
    // supplied PCM. The callback makes no allocations, locks, FFTs or waits.
    void process(const float* left, const float* right, std::size_t frames) noexcept
    {
        const auto token = activeObserver.load(std::memory_order_acquire);
        if (!token || !left || !right || !frames) return;
        const auto stream = streamRevision.load(std::memory_order_acquire);
        if ((stream & 1u) || preparedRate.load(std::memory_order_acquire) == 0) return;
        const auto write = writePosition.load(std::memory_order_relaxed);
        const auto read = readPosition.load(std::memory_order_acquire);
        const auto free = capacityFrames - std::size_t(write - read);
        const auto count = std::min(frames, free);
        for (std::size_t i = 0; i < count; ++i)
            queue[(write + i) & (capacityFrames - 1)] = {left[i], right[i], token, stream, sequence + i};
        sequence += frames; // Includes dropped frames, making any later hole explicit.
        if (count) writePosition.store(write + count, std::memory_order_release);
        if (count != frames) dropRevision.fetch_add(1, std::memory_order_release);
    }

    // At most maxReadFrames queue entries are examined or copied. The supplied
    // arrays must have room for min(capacity,maxReadFrames) floats, must not alias
    // each other or audio buffers, and belong exclusively to the reader.
    // A return value never combines samples across an observation/lifecycle/drop.
    SpectrumReadResult readObservation(float* left, float* right, std::size_t capacity) noexcept
    {
        SpectrumReadResult result;
        result.generation = readerGeneration;
        if (!observerToken) return result;
        const auto stream = streamRevision.load(std::memory_order_acquire);
        result.lifecycleRevision = stream;
        if (stream & 1u) { pendingGap = true; result.gap = true; return result; }
        result.sampleRate = preparedRate.load(std::memory_order_acquire);
        const auto drops = dropRevision.load(std::memory_order_acquire);
        const bool dropped = drops != readerDrops;
        if (stream != readerStream || dropped)
        {
            if (stream != readerStream) ++readerGeneration;
            readerStream = stream;
            readerDrops = drops;
            haveSequence = false;
            pendingGap = true;
            // On a drop, prefer fresh audio to an old full queue. Only the
            // consumer advances this index, so an in-flight producer is safe.
            if (dropped)
                readPosition.store(writePosition.load(std::memory_order_acquire), std::memory_order_release);
        }
        result.generation = readerGeneration;
        result.gap = pendingGap;
        if (!left || !right || !capacity || !result.sampleRate) return result;
        auto read = readPosition.load(std::memory_order_relaxed);
        const auto write = writePosition.load(std::memory_order_acquire);
        const auto budget = std::min({capacity, maxReadFrames, std::size_t(write - read)});
        for (std::size_t examined = 0; examined < budget; ++examined)
        {
            const auto& frame = queue[read & (capacityFrames - 1)];
            if (frame.observer != observerToken || frame.stream != stream)
            {
                ++read;
                haveSequence = false;
                pendingGap = true;
                result.gap = true;
                continue;
            }
            if (haveSequence && frame.sequence != nextSequence)
            {
                if (result.frames) break; // Next call starts a distinct segment.
                result.gap = true;
            }
            left[result.frames] = frame.left;
            right[result.frames] = frame.right;
            ++result.frames;
            ++read;
            nextSequence = frame.sequence + 1;
            haveSequence = true;
        }
        readPosition.store(read, std::memory_order_release);
        // A lifecycle/drop during the copy invalidates the returned window.
        // This bounded check discards the copied observation, never the audio.
        if (stream != streamRevision.load(std::memory_order_acquire)
            || drops != dropRevision.load(std::memory_order_acquire))
        {
            result.frames = 0;
            result.gap = true;
            result.sampleRate = 0;
            haveSequence = false;
            pendingGap = true;
        }
        else if (result.frames) pendingGap = false;
        return result;
    }

private:
    struct Frame
    {
        float left, right;
        std::uint64_t observer, stream, sequence;
    };
    void publishRate(double rate) noexcept
    {
        // Odd/even lifecycle revision protects the observer's rate snapshot.
        streamRevision.fetch_add(1, std::memory_order_acq_rel);
        preparedRate.store(rate, std::memory_order_release);
        streamRevision.fetch_add(1, std::memory_order_release);
    }
    std::unique_ptr<Frame[]> queue; // One fixed allocation at construction.
    alignas(64) std::atomic<std::uint64_t> writePosition{0};
    alignas(64) std::atomic<std::uint64_t> readPosition{0};
    std::atomic<std::uint64_t> activeObserver{0}, streamRevision{2}, dropRevision{0};
    std::atomic<double> preparedRate{0};
    std::uint64_t sequence = 0; // Audio producer only.
    std::uint64_t nextObserver = 0, observerToken = 0, readerStream = 0;
    std::uint64_t readerDrops = 0, readerGeneration = 0, nextSequence = 0;
    bool haveSequence = false, pendingGap = true; // Observer only.
};
}
