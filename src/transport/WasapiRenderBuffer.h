#pragma once
#include <audioclient.h>
#include <cstdint>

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
