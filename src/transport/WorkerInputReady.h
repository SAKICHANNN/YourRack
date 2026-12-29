#pragma once
#include "SharedTransport.h"
#include <string>

namespace aura::transport
{
// Setup/control threads derive this name once. The event has a distinct name
// because mappings and events share the Win32 kernel-object namespace.
inline std::wstring workerInputReadyName(const std::wstring& mappingName)
{ return mappingName + L"-InputReady"; }

// One render producer and one processing consumer. Publish the complete ring
// slot first, then signal a borrowed auto-reset event. No wait or allocation.
// A null event is reserved for independent legacy/offline ring fixtures.
inline bool pushWorkerInput(Ring& ring, const Packet& packet, HANDLE inputReady) noexcept
{
    if (!push(ring, packet)) return false;
    return !inputReady || SetEvent(inputReady) != FALSE;
}

enum class WorkerInputWait { signalled, timeout, failed };
inline WorkerInputWait waitWorkerInput(HANDLE inputReady) noexcept
{
    // The ring remains authoritative. Timeout rechecks stop/rate/input; it is
    // not a deadline failure and never switches production to timer polling.
    const DWORD result = WaitForSingleObject(inputReady, 10);
    if (result == WAIT_OBJECT_0) return WorkerInputWait::signalled;
    if (result == WAIT_TIMEOUT) return WorkerInputWait::timeout;
    return WorkerInputWait::failed;
}
}
