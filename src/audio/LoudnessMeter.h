#pragma once
#include "SampleRates.h"
#include "IntegratedLoudness.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace aura {
struct LoudnessObservation {
    uint64_t frames = 0; // Frames through the last completed 100 ms tick.
    uint32_t publication = 0; // Ephemeral coherent snapshot revision.
    uint64_t resetGeneration = 0;
    double momentaryLufs = -std::numeric_limits<double>::infinity();
    double shortTermLufs = -std::numeric_limits<double>::infinity();
    double integratedLufs = -std::numeric_limits<double>::infinity();
    bool momentaryReady = false, shortTermReady = false;
    bool momentaryValid = false, shortTermValid = false;
    bool integratedReady = false, integratedValid = false, integratedFull = false;
};

// Stereo K-weighted energy sum, with ungated rectangular 400 ms / 3 s
// sliding windows plus absolute/relative-gated integrated loudness, published
// every 100 ms. Integrated storage is bounded; no LRA or EBU Mode claim.
// ITU-R BS.1770-5 Annex 1; EBU Tech 3341. Rate-adjusted filter design follows
// libebur128's ebur128_init_filter (MIT; see licenses/LIBEBUR128-COPYING).
// One audio owner prepares/resets/releases/processes; those methods must not
// race each other. Readers may concurrently obtain a bounded atomic snapshot.
// Integrated pool is allocated only during prepare. No callback locks,
// allocation/free, PCM writes, audio delay or per-frame
// atomics. A nonfinite frame contaminates its bin and clears filter history;
// M/S validity recovers when it leaves each window; I stays invalid until reset.
class LoudnessMeter {
public:
    static_assert(std::atomic<double>::is_always_lock_free);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);

    bool prepare(double rate) noexcept {
        release();
        if (!supportedInternalProcessingSampleRate(rate)) return false;
        constexpr double pi = 3.141592653589793238462643383279502884;
        const double shelfK = std::tan(pi * 1681.974450955533 / rate);
        const double shelfQ = .7071752369554196;
        const double vh = std::pow(10., 3.999843853973347 / 20.);
        const double vb = std::pow(vh, .4996667741545416);
        const double shelfNorm = 1. + shelfK / shelfQ + shelfK * shelfK;
        shelf = {(vh + vb * shelfK / shelfQ + shelfK * shelfK) / shelfNorm,
                 2. * (shelfK * shelfK - vh) / shelfNorm,
                 (vh - vb * shelfK / shelfQ + shelfK * shelfK) / shelfNorm,
                 2. * (shelfK * shelfK - 1.) / shelfNorm,
                 (1. - shelfK / shelfQ + shelfK * shelfK) / shelfNorm};
        const double rlbK = std::tan(pi * 38.13547087602444 / rate);
        const double rlbNorm = 1. + rlbK / .5003270373238773 + rlbK * rlbK;
        // The RLB numerator is deliberately NOT divided by rlbNorm.
        rlb = {1., -2., 1., 2. * (rlbK * rlbK - 1.) / rlbNorm,
               (1. - rlbK / .5003270373238773 + rlbK * rlbK) / rlbNorm};
        if (!integrated.prepare()) return false;
        binFrames = uint32_t(rate) / 10u; // Exact for all eight internal rates.
        return true;
    }
    bool prepared() const noexcept { return binFrames != 0; }
    void release() noexcept { binFrames = 0; integrated.release(); reset(); }
    void reset(uint64_t generation = 0) noexcept {
        states = {}; bins = {}; binPosition = completedBins = count = 0;
        frames = 0; binEnergy = 0; binInvalid = false;
        integrated.reset(); resetGeneration = generation;
        LoudnessObservation cleared; cleared.resetGeneration = generation; publish(cleared);
    }
    void process(const float* left, const float* right, std::size_t size) noexcept {
        if (!binFrames || !left || !right) return;
        for (std::size_t i = 0; i < size; ++i) {
            const double l = left[i], r = right[i];
            if (!std::isfinite(l) || !std::isfinite(r)) {
                binInvalid = true; states = {}; integrated.invalidate();
            } else {
                const double kl = states[0][1].process(rlb, states[0][0].process(shelf, l));
                const double kr = states[1][1].process(rlb, states[1][0].process(shelf, r));
                const double energy = kl * kl + kr * kr;
                if (std::isfinite(energy)) binEnergy += energy;
                else { binInvalid = true; states = {}; integrated.invalidate(); }
            }
            ++frames;
            if (++count == binFrames) completeBin();
        }
    }
    bool read(LoudnessObservation& result) const noexcept {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto before = revision.load();
            if (before & 1u) continue;
            LoudnessObservation candidate;
            candidate.publication = before;
            candidate.frames = publishedFrames.load();
            candidate.resetGeneration = publishedResetGeneration.load();
            candidate.momentaryLufs = publishedMomentary.load();
            candidate.shortTermLufs = publishedShortTerm.load();
            candidate.integratedLufs = publishedIntegrated.load();
            const auto flags = publishedFlags.load();
            candidate.momentaryReady = (flags & 1u) != 0;
            candidate.shortTermReady = (flags & 2u) != 0;
            candidate.momentaryValid = (flags & 4u) != 0;
            candidate.shortTermValid = (flags & 8u) != 0;
            candidate.integratedReady = (flags & 16u) != 0;
            candidate.integratedValid = (flags & 32u) != 0;
            candidate.integratedFull = (flags & 64u) != 0;
            if (before == revision.load()) { result = candidate; return true; }
        }
        return false; // Leave the caller's previous snapshot intact.
    }
private:
    struct Coefficients { double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };
    struct Biquad {
        double z1 = 0, z2 = 0;
        double process(const Coefficients& c, double x) noexcept {
            const double y = c.b0 * x + z1;
            z1 = c.b1 * x - c.a1 * y + z2;
            z2 = c.b2 * x - c.a2 * y;
            // Discard states far below even float PCM's minimum energy to
            // bound silent tails without requiring a host FTZ/DAZ setting.
            if (std::abs(z1) < 1e-100) z1 = 0;
            if (std::abs(z2) < 1e-100) z2 = 0;
            return y;
        }
    };
    struct Bin { double energy = 0; bool invalid = false; };
    void window(std::size_t length, bool& valid, double& lufs, double* mean = nullptr) const noexcept {
        double energy = 0; valid = true;
        for (std::size_t i = 0; i < length; ++i) {
            const auto& bin = bins[(binPosition + bins.size() - 1 - i) % bins.size()];
            energy += bin.energy; valid = valid && !bin.invalid;
        }
        if (mean) *mean = energy / (double(binFrames) * double(length));
        if (!valid) lufs = std::numeric_limits<double>::quiet_NaN();
        else lufs = energy == 0 ? -std::numeric_limits<double>::infinity()
                               : -.691 + 10. * std::log10(energy / (double(binFrames) * double(length)));
    }
    void completeBin() noexcept {
        bins[binPosition] = {binEnergy, binInvalid};
        binPosition = (binPosition + 1) % bins.size();
        if (completedBins < bins.size()) ++completedBins;
        LoudnessObservation observation;
        observation.frames = frames;
        observation.resetGeneration = resetGeneration;
        observation.momentaryReady = completedBins >= 4;
        observation.shortTermReady = completedBins >= 30;
        if (observation.momentaryReady) {
            double mean = 0;
            window(4, observation.momentaryValid, observation.momentaryLufs, &mean);
            if (observation.momentaryValid) integrated.addBlock(mean);
        }
        if (observation.shortTermReady)
            window(30, observation.shortTermValid, observation.shortTermLufs);
        observation.integratedReady = observation.momentaryReady;
        observation.integratedFull = integrated.full();
        observation.integratedValid = observation.integratedReady && integrated.valid();
        observation.integratedLufs = observation.integratedValid ? integrated.loudness()
            : std::numeric_limits<double>::quiet_NaN();
        publish(observation);
        count = 0; binEnergy = 0; binInvalid = false;
    }
    void publish(const LoudnessObservation& value) noexcept {
        // Sequential consistency makes the atomic payload and revision one
        // coherent snapshot. This executes at 10 Hz, never per sample.
        revision.fetch_add(1);
        publishedFrames.store(value.frames);
        publishedResetGeneration.store(value.resetGeneration);
        publishedMomentary.store(value.momentaryLufs);
        publishedShortTerm.store(value.shortTermLufs);
        publishedIntegrated.store(value.integratedLufs);
        publishedFlags.store((value.momentaryReady ? 1u : 0u) | (value.shortTermReady ? 2u : 0u)
                             | (value.momentaryValid ? 4u : 0u) | (value.shortTermValid ? 8u : 0u)
                             | (value.integratedReady ? 16u : 0u) | (value.integratedValid ? 32u : 0u)
                             | (value.integratedFull ? 64u : 0u));
        revision.fetch_add(1);
    }
    Coefficients shelf{}, rlb{};
    std::array<std::array<Biquad, 2>, 2> states{};
    std::array<Bin, 30> bins{};
    std::size_t binPosition = 0, completedBins = 0;
    uint32_t binFrames = 0, count = 0;
    uint64_t frames = 0;
    uint64_t resetGeneration = 0;
    IntegratedLoudness integrated;
    double binEnergy = 0;
    bool binInvalid = false;
    std::atomic<uint64_t> publishedFrames{0};
    std::atomic<uint64_t> publishedResetGeneration{0};
    std::atomic<double> publishedMomentary{-std::numeric_limits<double>::infinity()};
    std::atomic<double> publishedShortTerm{-std::numeric_limits<double>::infinity()};
    std::atomic<double> publishedIntegrated{-std::numeric_limits<double>::infinity()};
    std::atomic<uint32_t> publishedFlags{0}, revision{0};
};
}
