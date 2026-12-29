#pragma once
#include "ChannelAlignmentKernel.h"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace aura
{
// Optional finite-FIR stereo alignment, distinct from the exact legacy integer
// delay. A fixed 64-sample common delay is reported separately from the user's
// intentional relative delays. Static fractional targets approximate ideal
// delay; changing targets crossfades two warm responses and can comb.
// One audio owner calls setSettings/process. Preparation, reset, release and
// destruction require quiescence. All storage/design belongs to prepare.
class FractionalAlignmentKernel
{
public:
    FractionalAlignmentKernel();
    ~FractionalAlignmentKernel();
    FractionalAlignmentKernel(const FractionalAlignmentKernel&) = delete;
    FractionalAlignmentKernel& operator=(const FractionalAlignmentKernel&) = delete;
    bool prepare(const ChannelAlignmentSettings&, double sampleRate) noexcept;
    bool setSettings(const ChannelAlignmentSettings&) noexcept;
    // Null channel pointers are a no-op, as in ChannelAlignmentKernel.
    // Unprepared non-null outputs are cleared; an empty call advances nothing.
    void process(float* left, float* right, std::size_t frames) noexcept;
    void reset() noexcept;
    void release() noexcept;
    bool isPrepared() const noexcept;
    std::uint32_t latencyFrames() const noexcept;
    // Maximum causal FIR lag, ceil(rate*20ms)+128; includes common latency.
    std::size_t requiredHistorySamples() const noexcept;
    // Canonical 0.001-ms setting converted to intentional relative samples.
    // Does not include common latency. Invalid settings/rates return -1.
    static double targetDelaySamples(float milliseconds, double sampleRate) noexcept;
private:
    struct State;
    std::unique_ptr<State> state;
};
}
