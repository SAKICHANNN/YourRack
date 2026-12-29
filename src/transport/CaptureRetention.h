#pragma once
#include "audio/SampleRates.h"
#include <algorithm>
#include <cstdint>

namespace aura::transport
{
// Native engine-held PCM is storage, not an extra startup prefill. Keep enough
// software headroom for two target windows and filter history when catching up.
// The endpoint still decides its actual capacity; packet bounds stay separate.
inline uint64_t nativeCaptureDuration100ns(uint32_t rate, uint32_t target,
                                         uint32_t fifoCapacity, uint32_t lookahead,
                                         bool retainDuringIdleRecovery = false) noexcept
{
    if (!supportedAudioSampleRate(rate) || !target || target > 131072 || !lookahead) return 0;
    const uint64_t reserved = uint64_t(target) * 2 + uint64_t(lookahead) * 4;
    if (fifoCapacity <= reserved || uint64_t(fifoCapacity) - reserved < target) return 0;
    const uint64_t room = uint64_t(fifoCapacity) - reserved;
    // Pair the ordinary 250 ms retention with the extra 250 ms of idle
    // recovery where the software FIFO can absorb the native backlog.
    const uint64_t window = uint64_t(rate) / (retainDuringIdleRecovery ? 2 : 4);
    const uint64_t retainedFrames = std::max(uint64_t(target), std::min(window, room));
    // Initialize rounds fractional frame requests up. Floor the time conversion
    // so that this rounding cannot request one frame beyond the FIFO budget.
    return retainedFrames * 10000000ull / rate;
}
}
