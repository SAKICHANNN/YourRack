#pragma once
#include <cstddef>
#include <memory>
#include <vector>

namespace aura
{
// Audio-owner-only scheduled, identical-mono stereo FIR. Preparation, release,
// reset and destruction require quiescence. No cross-thread publication inside.
class ScheduledStereoFir
{
public:
    static constexpr std::size_t latencySamples = 256, maxIrSamples = 131072, headSamples = 8192;
    class Bank
    {
    public:
        Bank();
        ~Bank();
        Bank(const Bank&) = delete;
        Bank& operator=(const Bank&) = delete;
        Bank(Bank&&) = delete;
        Bank& operator=(Bank&&) = delete;
        bool isPrepared() const noexcept;
        std::size_t irLength() const noexcept;
    private:
        friend class ScheduledStereoFir;
        struct Data;
        std::unique_ptr<Data> data;
    };
    ScheduledStereoFir();
    ~ScheduledStereoFir();
    ScheduledStereoFir(const ScheduledStereoFir&) = delete;
    ScheduledStereoFir& operator=(const ScheduledStereoFir&) = delete;
    // >8192 taps only. Invalidates destination on failure. A running/referenced
    // bank must never be recompiled or destroyed; mutable state is audio-owned.
    static bool prepareBank(const std::vector<float>& monoImpulse, Bank&);
    bool prepare(const std::vector<float>& monoImpulse);
    void release() noexcept;
    void reset() noexcept;
    bool isPrepared() const noexcept;
    std::size_t irLength() const noexcept;
    std::size_t preparedInputHistorySamples() const noexcept;
    // Same exact length, one fresh candidate. Each external bank is one-shot
    // until off-thread recompilation. Caller retains it while pending/active.
    // Priming lasts max(publication+8704,next coarse job-start+8448); fade then
    // blends sanitized full responses with weights (1..fadeFrames)/fadeFrames.
    // Acknowledgement includes clearing all old-bank scheduled-job references.
    bool beginTransition(Bank&, std::size_t fadeFrames) noexcept;
    Bank* activeBank() const noexcept;
    bool transitionPending() const noexcept;
    void process(const float* left, const float* right,
                 float* outLeft, float* outRight, std::size_t frames) noexcept;
private:
    struct State;
    std::unique_ptr<State> state;
};
}
