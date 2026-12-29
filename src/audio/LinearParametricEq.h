#pragma once

#include "ParametricEqKernel.h"
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace aura
{
// Analytic RBJ magnitude -> symmetric finite FIR. Design and ownership changes
// run outside audio; the existing convolution engines own signal scheduling.
class LinearParametricEq final
{
public:
    struct Design
    {
        std::vector<float> impulse;
        std::size_t groupDelaySamples = 0;
        double maximumErrorDb = 0, worstErrorHz = 0;
    };
    static constexpr std::size_t maximumTaps = 131071;
    static constexpr double maximumErrorDb = .10;
    // Stopped design may increase FIR length to meet its error limit.
    static std::size_t minimumLatencySamples(double rate, bool preferShorter = false) noexcept;
    // fixedTaps=0 permits bounded length growth during stopped preparation.
    // The diagnostic is sampled (FFT bins plus band/edge probes), not a
    // continuous error certificate. Failure leaves no playable coefficients.
    static bool design(const EqSettings&, double rate, std::size_t fixedTaps,
                       Design&, std::string& error, const std::atomic<bool>* cancel = nullptr,
                       bool preferShorter = false, bool adjustableShelfQ = false);
    using ReadSettings = bool (*)(const void*, EqSettings&) noexcept;
    LinearParametricEq();
    ~LinearParametricEq();
    LinearParametricEq(const LinearParametricEq&) = delete;
    LinearParametricEq& operator=(const LinearParametricEq&) = delete;
    bool prepare(const EqSettings&, double rate, const void* owner, ReadSettings,
                 bool preferShorter = false, bool adjustableShelfQ = false);
    // Quiescent owner. Preserve requested controls as an unprepared draft,
    // retaining whether any requested/partly faded update was cancelled.
    void release(const EqSettings& requested);
    void reset() noexcept;
    void process(float* left, float* right, std::size_t frames) noexcept;
    void observeChanges(std::atomic<std::uint64_t>*) noexcept;
    // Control/status callers only. These snapshots may take a mutex; process
    // never calls them. A parameter write not yet polled is also unapplied.
    bool pending(const EqSettings&) const noexcept;
    bool requestedIsAudible(const EqSettings&) const noexcept;
    EqSettings audibleSettings() const;
    std::string error() const;
    bool cancelledOnRelease() const noexcept;
    std::size_t tapCount() const noexcept;
    std::size_t groupDelaySamples() const noexcept;
    std::size_t latencySamples() const noexcept;
    std::size_t inputHistorySamples() const noexcept;
    double measuredErrorDb() const noexcept;
    std::vector<float> impulse() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
