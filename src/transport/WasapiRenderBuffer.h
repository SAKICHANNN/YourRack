#pragma once
#include "SharedTransport.h"
#include <audioclient.h>
#include <algorithm>
#include <cstdint>

namespace aura
{
// GetBufferSize reports the entire device allocation, not the packet size
// required by a shared-mode wake. Keep both the amount of audio queued and
// the work requested from the DSP bounded independently of that allocation.
struct WasapiRenderBuffer
{
    uint32_t queue = 0;
    uint32_t burst = 0;

    constexpr uint32_t writable(uint32_t padding) const noexcept
    {
        return padding < queue ? std::min(queue - padding, burst) : 0;
    }
};

constexpr WasapiRenderBuffer planWasapiRenderBuffer(bool exclusive, uint32_t period, uint32_t capacity) noexcept
{
    constexpr uint32_t packetLimit = 8192;
    constexpr uint32_t reserveLimit = transport::maximumReservedQuanta * transport::frames;
    static_assert(reserveLimit <= packetLimit);
    if (!capacity || !period || period > packetLimit) return {};
    // Event-driven exclusive streams must always submit the entire (possibly
    // driver-aligned) packet. Never subdivide or truncate that packet.
    if (exclusive) return capacity <= packetLimit ? WasapiRenderBuffer{capacity, capacity} : WasapiRenderBuffer{};
    if (period > capacity || period > reserveLimit || capacity > 2 * packetLimit) return {};
    if (capacity <= reserveLimit) return {capacity, capacity};
    // In particular, a 384 kHz shared engine can supply 8448 frames for a
    // 3840-frame period. Keep a deep queue and request at most one period
    // plus one worker block to catch up after an irregular wake. No loop
    // issues a second request before the next event.
    const uint32_t queue = std::min(capacity, packetLimit);
    const uint32_t burst = std::min(period + transport::frames, reserveLimit);
    // Only enable the bounded path for a queue refillable by two writes.
    // Do not turn a small-period stream into a deep, high-latency queue
    // just because a device reported an unusually large allocation.
    if (queue > 2 * burst) return {};
    return {queue, burst};
}
}

namespace aura::transport
{
// An exclusive GetBuffer failure owns no packet. The caller keeps its
// prepared PCM while this waits for one more device event.
template <typename CanRetry, typename Acquire>
HRESULT retryExclusiveRenderBuffer(HANDLE stopEvent, HANDLE renderEvent, DWORD timeout,
                                   CanRetry canRetry, Acquire acquire, uint32_t* observedWait) noexcept
{
    if (!canRetry()) return AUDCLNT_E_BUFFER_ERROR;
    const HANDLE events[]{stopEvent, renderEvent};
    const auto wait = WaitForMultipleObjects(2, events, FALSE, timeout);
    const auto waitError = wait == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    if (observedWait) *observedWait = wait;
    if (wait == WAIT_OBJECT_0) return S_FALSE;
    if (wait == WAIT_FAILED) return HRESULT_FROM_WIN32(waitError);
    if (wait != WAIT_OBJECT_0 + 1 || !canRetry()) return AUDCLNT_E_BUFFER_ERROR;
    return acquire();
}
}
