#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <array>
#include "audio/SampleRates.h"
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <type_traits>
#include <windows.h>

namespace aura::transport
{
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line padding in the pinned IPC ABI.
#endif
// Versioned Windows-only IPC ABI. Exactly one producer and consumer per ring.
// Interlocked operations provide cross-process ordering; no C++ mutex or waits.
constexpr uint32_t magic = 0x41555241, version = 6, frames = 256, capacity = 64;
// Shared::stop stays one atomic LONG. Every nonzero value stops processing.
// Only a confirmed handoff may release the old, no-longer-authoritative save.
enum class StopReason : LONG { normal = 1, retiredAfterHandoff = 2 };
// Keep more than half the ring free for publication/burst headroom.
constexpr uint32_t maximumReservedQuanta = capacity / 2 - 1;
static_assert((capacity & (capacity - 1)) == 0);
constexpr bool supportedSampleRate(uint32_t rate) noexcept
{ return aura::supportedAudioSampleRate(rate); }
enum class HistoryKind : uint32_t { unprepared = 0, finite = 1, unknown = 2 };
constexpr uint32_t maximumPreparedLatency = 524288;
constexpr uint64_t maximumWarmupCoverage = 2625520;
struct PreparedContract
{
    uint32_t latencySamples = 0, sampleRate = 0, preparedSampleRate = 0;
    HistoryKind historyKind = HistoryKind::unprepared;
    uint64_t historySamples = 0, warmupCoverageSamples = 0;
    bool operator==(const PreparedContract&) const noexcept = default;
};
inline bool validPreparedContract(const PreparedContract& c) noexcept
{
    return supportedSampleRate(c.sampleRate) && c.preparedSampleRate == c.sampleRate
        && c.latencySamples <= maximumPreparedLatency
        && c.warmupCoverageSamples >= c.latencySamples && c.warmupCoverageSamples <= maximumWarmupCoverage
        && ((c.historyKind == HistoryKind::finite && c.historySamples == c.warmupCoverageSamples)
            || (c.historyKind == HistoryKind::unknown && c.historySamples == 0));
}
inline uint64_t warmupQuanta(const PreparedContract& c) noexcept
{ return (c.warmupCoverageSamples + frames - 1) / frames + 1; }
struct Packet
{
    uint64_t sequence = 0;
    uint32_t count = 0, flags = 0;
    std::array<std::array<float, frames>, 2> audio{};
};
struct alignas(64) Ring
{
    alignas(64) volatile LONG read = 0;
    alignas(64) volatile LONG write = 0;
    std::array<Packet, capacity> packets{};
};
inline uint32_t acquire(volatile LONG &value) noexcept
{
    return static_cast<uint32_t>(InterlockedCompareExchange(&value, 0, 0));
}
inline bool push(Ring &ring, const Packet &packet) noexcept
{
    if (packet.count == 0 || packet.count > frames)
        return false;
    const auto w = acquire(ring.write), r = acquire(ring.read);
    if (w - r >= capacity)
        return false;
    ring.packets[w & (capacity - 1)] = packet;
    InterlockedExchange(&ring.write, static_cast<LONG>(w + 1));
    return true;
}
inline bool pop(Ring &ring, Packet &packet) noexcept
{
    const auto r = acquire(ring.read), w = acquire(ring.write);
    if (r == w)
        return false;
    packet = ring.packets[r & (capacity - 1)];
    InterlockedExchange(&ring.read, static_cast<LONG>(r + 1));
    return true;
}
struct Shared
{
    uint32_t signature = magic, protocol = version, bytes = sizeof(Shared), ownerPid = 0;
    uint32_t latencySamples = 0;
    // Owner declares once before child creation. Worker acknowledges only its
    // successfully prepared graph, published before ready release/acquire and
    // never cleared during shutdown. After ack both fields are immutable.
    uint32_t sampleRate = 48000, preparedSampleRate = 0;
    char initializationError[256]{};
    HistoryKind historyKind = HistoryKind::unprepared;
    uint64_t historySamples = 0, warmupCoverageSamples = 0;
    alignas(64) volatile LONG ready = 0, stop = 0, active = 0;
    Ring input, output;
};
static_assert(std::is_standard_layout_v<Shared> && std::is_trivially_copyable_v<Shared>);
static_assert(alignof(Ring) == 64 && offsetof(Ring, write) == 64);
static_assert(offsetof(Shared, sampleRate) == 20 && offsetof(Shared, preparedSampleRate) == 24
    && offsetof(Shared, historyKind) == 284 && offsetof(Shared, historySamples) == 288
    && offsetof(Shared, warmupCoverageSamples) == 296 && offsetof(Shared, ready) == 320);
inline PreparedContract preparedContract(const Shared& s) noexcept
{ return {s.latencySamples, s.sampleRate, s.preparedSampleRate, s.historyKind, s.historySamples, s.warmupCoverageSamples}; }
inline bool unpreparedDeclaration(const Shared& s) noexcept
{
    return supportedSampleRate(s.sampleRate) && s.preparedSampleRate == 0 && s.latencySamples == 0
        && s.historyKind == HistoryKind::unprepared && s.historySamples == 0 && s.warmupCoverageSamples == 0;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif
class Mapping
{
  public:
    ~Mapping()
    {
        if (data)
            UnmapViewOfFile(data);
        if (handle)
            CloseHandle(handle);
    }
    bool open(const std::wstring &name, bool create)
    {
        if (handle)
            return false;
        handle = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared),
                                             name.c_str())
                        : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        if (!handle)
            return false;
        if (create && GetLastError() == ERROR_ALREADY_EXISTS)
            return false;
        data = static_cast<Shared *>(MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
        if (!data)
            return false;
        if (create)
        {
            // No constructors/allocations are invoked by the processing thread.
            new (data) Shared{};
            data->signature = magic;
            data->protocol = version;
            data->bytes = sizeof(Shared);
            data->ownerPid = GetCurrentProcessId();
        }
        return data->signature == magic && data->protocol == version && data->bytes == sizeof(Shared);
    }
    Mapping() = default;
    Mapping(const Mapping &) = delete;
    Mapping &operator=(const Mapping &) = delete;
    Shared *data = nullptr;

  private:
    HANDLE handle = nullptr;
};

// Fixed-deadline consumer: never waits. Old results cannot become current audio.
// Future packet remains queued until its sequence is requested.
inline bool renderAt(Ring &ring, uint64_t expected, Packet &out, uint64_t &lateDropped) noexcept
{
    out = {};
    out.sequence = expected;
    out.count = frames;
    for (uint32_t visited = 0; visited < capacity; ++visited)
    {
        const auto r = acquire(ring.read);
        if (r == acquire(ring.write))
            return false;
        const auto &head = ring.packets[r & (capacity - 1)];
        if (head.sequence > expected)
            return false;
        if (head.sequence < expected)
        {
            InterlockedExchange(&ring.read, static_cast<LONG>(r + 1));
            ++lateDropped;
            continue;
        }
        Packet candidate;
        pop(ring, candidate);
        if (candidate.count == 0 || candidate.count > frames)
            return false;
        out = candidate;
        return true;
    }
    return false;
}
} // namespace aura::transport
