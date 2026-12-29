#pragma once
#include "SampleRates.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace aura {
struct StereoObservation {
    uint64_t frames = 0;
    uint32_t publication = 0; // Ephemeral snapshot revision, not an audio/state parameter.
    double leftRms = 0, rightRms = 0, correlation = 0;
    bool validSignal = false, validCorrelation = false;
};

// Fixed, non-overlapping 300 ms windows of the supplied PCM, including DC.
// No audio ownership, allocation, locks, filtering or audio delay. Single writer;
// readers make bounded attempts at an atomic snapshot, never spinning on audio.
class StereoObservationMeter {
public:
    static_assert(std::atomic<double>::is_always_lock_free);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    bool prepare(double rate) noexcept {
        release();
        if (!supportedInternalProcessingSampleRate(rate)) return false;
        window = uint32_t(std::round(rate * .3)); return true;
    }
    void release() noexcept { window = 0; reset(); }
    void reset() noexcept {
        count = 0; frames = 0; leftEnergy = rightEnergy = cross = 0; invalid = false;
        publish({});
    }
    void process(const float* left, const float* right, size_t size) noexcept {
        if (!window || !left || !right) return;
        for (size_t i = 0; i < size; ++i) {
            const double l = left[i], r = right[i];
            if (!std::isfinite(l) || !std::isfinite(r)) invalid = true;
            else { leftEnergy += l * l; rightEnergy += r * r; cross += l * r; }
            ++frames;
            if (++count == window) {
                StereoObservation result; result.frames = frames; result.validSignal = !invalid;
                if (!invalid) {
                    result.leftRms = std::sqrt(leftEnergy / window);
                    result.rightRms = std::sqrt(rightEnergy / window);
                    result.validCorrelation = result.leftRms > 1e-6 && result.rightRms > 1e-6;
                    if (result.validCorrelation)
                        result.correlation = std::clamp(cross / (std::sqrt(leftEnergy) * std::sqrt(rightEnergy)), -1., 1.);
                }
                publish(result);
                count = 0; leftEnergy = rightEnergy = cross = 0; invalid = false;
            }
        }
    }
    bool read(StereoObservation& result) const noexcept {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto before = revision.load(); if (before & 1u) continue;
            StereoObservation candidate;
            candidate.publication = before;
            candidate.frames = publishedFrames.load();
            candidate.leftRms = publishedLeft.load(); candidate.rightRms = publishedRight.load();
            candidate.correlation = publishedCorrelation.load();
            const auto status = publishedStatus.load();
            candidate.validSignal = (status & 1u) != 0; candidate.validCorrelation = (status & 2u) != 0;
            if (before == revision.load()) { result = candidate; return true; }
        }
        return false;
    }
private:
    void publish(const StereoObservation& value) noexcept {
        // Sequentially consistent atomic fields preserve a coherent snapshot.
        // Publication is once per 300 ms window; no per-sample atomic operations.
        revision.fetch_add(1);
        publishedFrames.store(value.frames); publishedLeft.store(value.leftRms);
        publishedRight.store(value.rightRms); publishedCorrelation.store(value.correlation);
        publishedStatus.store((value.validSignal ? 1u : 0u) | (value.validCorrelation ? 2u : 0u));
        revision.fetch_add(1);
    }
    uint32_t window = 0, count = 0;
    uint64_t frames = 0;
    double leftEnergy = 0, rightEnergy = 0, cross = 0;
    bool invalid = false;
    std::atomic<uint64_t> publishedFrames{0};
    std::atomic<double> publishedLeft{0}, publishedRight{0}, publishedCorrelation{0};
    std::atomic<uint32_t> publishedStatus{0}, revision{0};
};
}
