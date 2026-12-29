#pragma once
#include "CaptureCallTiming.h"
#include <windows.h>
#include <audioclient.h>
#include <cstdint>

namespace aura
{
// Capture-thread owner. Only successfully published REAL capture packets renew
// this deadline. Source render events/submissions cannot conceal absent loopback.
class CaptureProgressDeadline
{
public:
    explicit CaptureProgressDeadline(uint64_t startMilliseconds) noexcept : last(startMilliseconds) {}
    void accepted(uint64_t nowMilliseconds, UINT32 frames) noexcept
    { if (frames) last = nowMilliseconds; }
    bool expired(uint64_t nowMilliseconds) const noexcept
    { return nowMilliseconds - last >= 2000; }
    DWORD remaining(uint64_t nowMilliseconds) const noexcept
    {
        const uint64_t elapsed = nowMilliseconds - last;
        return elapsed >= 2000 ? 0 : static_cast<DWORD>(2000 - elapsed);
    }
    enum class Service { eventOnly, sharedInput, loopback };
    DWORD waitMilliseconds(uint64_t nowMilliseconds, Service service) const noexcept
    {
        const auto left = remaining(nowMilliseconds);
        // A shared endpoint may already have a packet when its event is
        // delayed. Give normal events priority, but check the queue well
        // before the 2048-frame / 48 kHz trial target would run dry.
        if (service == Service::loopback && left > 10) return 10;
        if (service == Service::sharedInput && left > 15) return 15;
        return left;
    }
    bool timedOut(uint64_t nowMilliseconds, Service service, DWORD wait) const noexcept
    {
        // An exclusive capture buffer can only be read on its event.
        return expired(nowMilliseconds) || (service == Service::eventOnly && wait == WAIT_TIMEOUT);
    }
private:
    uint64_t last;
};
// Only for an explicitly selected SHARED source render client. The capture
// thread owns both this client and its loopback client. SILENT is interpreted
// by the Windows engine; no guessed source timeline is inserted into our FIFO.
struct SilenceSubmission
{
    HRESULT error = S_OK;
    UINT32 frames = 0;
};
struct SharedSilenceClock
{
    static int64_t tick() noexcept
    { LARGE_INTEGER value{}; return QueryPerformanceCounter(&value) ? value.QuadPart : 0; }
};
// Client/Render may be WASAPI interfaces or API-contract test doubles. This
// exact implementation is called by the backend; no allocation, wait or retry.
template <typename Client, typename Render, typename Clock = SharedSilenceClock>
SilenceSubmission submitSharedSilence(Client& client, Render& render, UINT32 capacity,
    transport::SourceFeedCalls* calls = nullptr) noexcept
{
    if (calls) { *calls = {}; calls->capacity = capacity; }
    if (!capacity || capacity > 8192) return {E_INVALIDARG, 0};
    UINT32 padding = 0;
    if (calls) { calls->padding.called = true; calls->padding.begin = Clock::tick(); }
    const HRESULT query = client.GetCurrentPadding(&padding);
    if (calls)
    {
        calls->padding.end = Clock::tick(); calls->padding.result = static_cast<std::int64_t>(query);
        if (SUCCEEDED(query))
        { calls->paddingFrames = padding; calls->paddingKnown = padding <= capacity; }
    }
    if (FAILED(query)) return {query, 0};
    if (padding > capacity) return {E_UNEXPECTED, 0};
    const UINT32 count = capacity - padding;
    if (calls) calls->requestedFrames = count;
    if (!count) return {};
    BYTE* bytes = nullptr;
    if (calls) { calls->getBuffer.called = true; calls->getBuffer.begin = Clock::tick(); }
    const HRESULT acquire = render.GetBuffer(count, &bytes);
    if (calls)
    { calls->getBuffer.end = Clock::tick(); calls->getBuffer.result = static_cast<std::int64_t>(acquire); }
    if (FAILED(acquire)) return {acquire, 0};
    // SILENT deliberately ignores buffer bytes. Every successful nonzero
    // GetBuffer is paired with one ReleaseBuffer of exactly the same size.
    if (calls) { calls->releaseBuffer.called = true; calls->releaseBuffer.begin = Clock::tick(); }
    const HRESULT release = render.ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT);
    if (calls)
    {
        calls->releaseBuffer.end = Clock::tick(); calls->releaseBuffer.result = static_cast<std::int64_t>(release);
        if (SUCCEEDED(release)) calls->submittedFrames = count;
    }
    return {release, SUCCEEDED(release) ? count : 0};
}
template <typename Client, typename Render>
SilenceSubmission primeAndStartSharedSilence(Client& client, Render& render, UINT32 capacity) noexcept
{
    // A newly initialised client must have an empty buffer. Do not silently
    // accept a reused/running source client as a fresh keep-alive stream.
    const auto primed = submitSharedSilence(client, render, capacity);
    if (FAILED(primed.error)) return primed;
    if (primed.frames != capacity) return {E_UNEXPECTED, primed.frames};
    return {client.Start(), primed.frames};
}
}
