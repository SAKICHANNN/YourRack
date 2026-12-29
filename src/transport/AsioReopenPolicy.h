#pragma once
#include <cmath>
#include <cstdint>
#include <initializer_list>

namespace aura
{
// Setup-thread policy only. Raw native format codes preserve byte order and
// justification; bit depth alone cannot identify an ASIO representation.
struct AsioReopenGuard
{
    bool enabled = false;
    uint32_t minFrames = 0, maxFrames = 0, preferredFrames = 0;
    int32_t granularity = 0, nativeType = -1;
    bool valid() const noexcept
    {
        bool native = false;
        for (const auto code : {0,1,2,3,4,8,9,10,11,16,17,18,19,20,24,25,26,27})
            native |= nativeType == code;
        return enabled && minFrames > 0 && maxFrames >= minFrames
            && preferredFrames >= minFrames && preferredFrames <= maxFrames
            && granularity >= -1 && native;
    }
    bool matches(double currentRate, uint32_t requestedRate, uint32_t minimum,
                 uint32_t maximum, uint32_t preferred, int32_t step,
                 int32_t leftNative, int32_t rightNative) const noexcept
    {
        return valid() && std::isfinite(currentRate) && currentRate == double(requestedRate)
            && requestedRate > 0 && minimum == minFrames && maximum == maxFrames
            && preferred == preferredFrames && step == granularity
            && leftNative == nativeType && rightNative == nativeType;
    }
};

// Shared by the native adapter and portable tests. A guarded reopen never calls
// the host setter, including a mismatch; the normal explicit-start policy stays.
template <typename Read, typename Set>
bool establishAsioRate(double requested, bool retainCurrent, double& observed, Read&& read, Set&& set)
{
    if (!std::isfinite(requested) || requested <= 0 || !read(observed) || !std::isfinite(observed)) return false;
    if (observed != requested && (retainCurrent || !set(requested))) return false;
    return read(observed) && observed == requested;
}
}
