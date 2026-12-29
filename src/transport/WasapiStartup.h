#pragma once
#include <Windows.h>
#include <atomic>

namespace aura
{
// Control-plane startup only. Stop takes precedence when both events are set;
// a completion event alone never grants permission to start an audio stream.
inline HRESULT waitForStartupPeer(HANDLE stop, HANDLE peerEvent,
                                 const std::atomic<bool>& ready, DWORD timeout = 10000) noexcept
{
    HANDLE events[2]{stop, peerEvent};
    const auto result = WaitForMultipleObjects(2, events, FALSE, timeout);
    if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (result == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
    return result == WAIT_OBJECT_0 + 1 && ready.load(std::memory_order_acquire) ? S_OK : E_ABORT;
}

// Guardian permission for staged default-output entry, before exclusive
// Initialize. This is not a peer-completion or physical-stream health event.
// Stop wins over permission, and a timeout never grants device access.
inline HRESULT waitForEntryGate(HANDLE stop, HANDLE gate, DWORD timeout = 10000) noexcept
{
    HANDLE events[2]{stop, gate};
    const auto result = WaitForMultipleObjects(2, events, FALSE, timeout);
    if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (result == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
    return result == WAIT_OBJECT_0 + 1 ? S_OK : E_ABORT;
}
}
