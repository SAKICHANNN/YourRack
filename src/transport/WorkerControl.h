#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace aura::control
{
constexpr uint32_t maxLanes = 8, maxSlots = 8, masterLane = 8, nameBytes = 96, capacity = 8;
constexpr uint32_t magic = 0x41554331, protocol = 12, maximumLatency = 262144;
constexpr uint32_t shortTermMatchFlag = 8u;
constexpr uint32_t channelAuditionFlag = 16u; // LaneView only; temporary single-channel selection.
constexpr uint32_t differenceAuditionFlag = 32u;
constexpr uint32_t comparisonAuditionFlags = 4u | differenceAuditionFlag;
enum class Op : uint32_t { gainDb = 1, pan, mute, solo, bypass, protection, editor, save = 8, referenceInput = 9, rmsMeasure = 10, rmsApply = 11, rmsReset = 12, sourceGainDb = 13, nodeGainDb = 14, loudnessMeasure = 15, channelAudition = 16, hostMix = 17, differenceAudition = 18 };
// All payloads are pointer-free, trivial Windows x64 storage. Value-initialize
// local packets before filling them; never share an STL object or plugin state.
struct Command { uint64_t sequence; Op op; uint32_t lane, slot; double value; };
struct SlotView { char name[nameBytes]; uint32_t flags, latency; float gainDb, peak, hostMix; }; // bypass=1, hasEditor=2, editorVisible=4
struct LaneView
{
    char name[nameBytes]; float gainDb, pan, peak; uint32_t flags, slotCount, latency; // mute=1, legacy solo=2, temporary audition=16
    std::array<SlotView, maxSlots> slots;
};
struct RmsMatchView
{
    uint32_t phase, issue; // ProcessGraph RmsMatchState / RmsMatchIssue numeric values.
    double referenceRms, wetRms, differenceDb; // Raw RMS diagnostics; K-weighted difference in LU when shortTermMatchFlag is set.
    float wetTrimDb, referenceTrimDb; // Actual active target attenuation, never boost.
    uint64_t measuredFrames;
};
// A client publishes its one immutable local slot via editorHostReady for idle
// preparation and the command ring for opening. Native handles stay lossless.
// Native handles and FILETIME identities never pass through floating point.
struct EditorHost
{
    uint64_t hwnd, ownerCreated;
    uint32_t ownerPid, reserved;
    std::array<char, 32> nonce;
};
struct EditorSurface
{
    uint64_t hwnd;
    std::array<char, 32> nonce;
    uint32_t lane, slot, reserved, error;
};
struct ProcessingTimeView
{
    // Recent ~0.5s audio-time weighted wall/budget ratio, worker-lifetime peak,
    // and latest block interval/budget. All zero means no current measurement.
    double meanPercent, peakPercent, lastMilliseconds, blockMilliseconds;
    uint64_t blocks;
    uint64_t completedQpc; // Same-host raw QPC ticks at the measured block end.
};
inline bool validEditorNonce(const std::array<char, 32>& nonce) noexcept
{
    for (const auto ch : nonce)
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    return true;
}
// GUI envelope values are distinct from all raw per-block diagnostic peaks.
// available identifies this payload, not audio freshness (completedQpc does).
struct DisplayPeaks
{
    uint32_t available;
    float input, output, source;
    std::array<float, maxLanes + 1> lanes;
    std::array<std::array<float, maxSlots>, maxLanes + 1> slots;
};
struct Snapshot
{
    uint64_t revision; uint32_t laneCount, latency; float inputPeak, outputPeak; uint32_t flags; // protection=1, clipped=2, referenceInput=4, short-term match=8
    float sourceGainDb, sourcePeak; // Processed input trim and its post-trim peak; inputPeak stays raw.
    std::array<LaneView, maxLanes + 1> lanes; // Actual lanes then fixed master index 8.
    RmsMatchView rms;
    EditorSurface editor;
    ProcessingTimeView processingTime;
    DisplayPeaks meters;
};
inline float displayPeak(const Snapshot& state, float raw, float envelope) noexcept
{ return state.meters.available ? envelope : raw; }
struct Reply { uint64_t sequence; uint32_t error; Snapshot state; }; // 0=telemetry, >0=command acknowledgement.

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line separation in this IPC ABI.
#endif
template<class Packet> struct alignas(64) Ring
{
    alignas(64) volatile LONG read;
    alignas(64) volatile LONG write;
    alignas(64) std::array<Packet, capacity> packets;
};
struct alignas(64) Shared
{
    uint32_t signature, protocol, bytes, routerPid, workerPid, reserved;
    uint64_t workerCreated;
    alignas(64) volatile LONG ready; // 0=unpublished, 1=ready, 2=server closed.
    alignas(64) volatile LONG clientPid; // One lifetime claim; never clear/reconnect.
    Ring<Command> commands;
    Ring<Reply> replies;
    alignas(64) EditorHost editorHost;
    volatile LONG editorHostReady; // Occupies former tail padding. Older clients can still open on demand.
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
static_assert(sizeof(void*) == 8 && sizeof(LONG) == 4 && sizeof(double) == 8, "Windows x64 control ABI only");
static_assert(std::is_standard_layout_v<Shared> && std::is_trivial_v<Shared> && std::is_trivially_copyable_v<Shared>);
// GUI-only freshness: a new telemetry revision cannot make a stalled audio
// completion current. QPC uses the existing same-host DSP timestamp.
inline bool signalPeaksCurrent(const ProcessingTimeView& state, uint32_t maximumAgeMs = 350) noexcept
{
    if (!state.blocks || !state.completedQpc) return false;
    static const int64_t frequency = [] { LARGE_INTEGER f{}; return QueryPerformanceFrequency(&f) ? f.QuadPart : int64_t(0); }();
    LARGE_INTEGER now{};
    if (frequency <= 0 || !QueryPerformanceCounter(&now) || now.QuadPart < 0
        || state.completedQpc > uint64_t(now.QuadPart)) return false;
    return double(uint64_t(now.QuadPart)-state.completedQpc) * 1000.0 / double(frequency) <= maximumAgeMs;
}
inline bool signalPeaksCurrent(const Snapshot& state, uint32_t maximumAgeMs = 350) noexcept
{ return signalPeaksCurrent(state.processingTime,maximumAgeMs); }
static_assert(std::is_standard_layout_v<Command> && std::is_trivial_v<Command>);
static_assert(std::is_standard_layout_v<Snapshot> && std::is_trivial_v<Snapshot>);
static_assert(std::is_standard_layout_v<Reply> && std::is_trivial_v<Reply>);
static_assert(sizeof(Command) == 32 && offsetof(Command, sequence) == 0 && offsetof(Command, value) == 24);
static_assert(sizeof(EditorHost) == 56 && sizeof(EditorSurface) == 56);
static_assert(sizeof(SlotView) == 116 && sizeof(LaneView) == 1048 && sizeof(RmsMatchView) == 48
    && sizeof(ProcessingTimeView) == 48 && offsetof(ProcessingTimeView, completedQpc) == 40
    && offsetof(Snapshot, processingTime) == 9576 && offsetof(Snapshot, meters) == 9624 && sizeof(DisplayPeaks) == 340 && sizeof(Snapshot) == 9968 && sizeof(Reply) == 9984);
static_assert(alignof(Shared) == 64 && offsetof(Shared, workerCreated) == 24 && offsetof(Shared, ready) == 64
    && offsetof(Shared, clientPid) == 128 && offsetof(Shared, commands) == 192 && offsetof(Shared, replies) == 576
    && offsetof(Shared, editorHost) == 80576 && offsetof(Shared, editorHostReady) == 80632 && sizeof(Shared) == 80640);
static_assert(alignof(Ring<Command>) == 64 && offsetof(Ring<Command>, read) == 0 && offsetof(Ring<Command>, write) == 64
    && offsetof(Ring<Command>, packets) == 128 && sizeof(Ring<Command>) == 384);
static_assert(alignof(Ring<Reply>) == 64 && offsetof(Ring<Reply>, read) == 0 && offsetof(Ring<Reply>, write) == 64
    && offsetof(Ring<Reply>, packets) == 128 && sizeof(Ring<Reply>) == 80000);
static_assert(offsetof(Shared, workerCreated) % 8 == 0 && offsetof(Shared, ready) % 4 == 0 && offsetof(Shared, clientPid) % 4 == 0);
static_assert((capacity & (capacity - 1)) == 0 && capacity < (uint32_t(1) << 31));

// Windows Interlocked operations are full fences, including cross-process
// mapped views. Exactly one producer and one consumer per ring. No waits,
// allocation, reset or overwrite; full/corrupt distances leave payload intact.
inline uint32_t acquire(volatile LONG& value) noexcept
{ return static_cast<uint32_t>(InterlockedCompareExchange(&value, 0, 0)); }
inline void publish(volatile LONG& value, uint32_t bits) noexcept
{ InterlockedExchange(&value, std::bit_cast<LONG>(bits)); }
template<class Packet> bool push(Ring<Packet>& ring, const Packet& packet) noexcept
{
    static_assert(std::is_trivially_copyable_v<Packet>);
    const auto w = acquire(ring.write), r = acquire(ring.read);
    if (w - r >= capacity) return false;
    ring.packets[w & (capacity - 1)] = packet; publish(ring.write, w + 1); return true;
}
template<class Packet> bool pop(Ring<Packet>& ring, Packet& packet) noexcept
{
    static_assert(std::is_trivially_copyable_v<Packet>);
    const auto r = acquire(ring.read), w = acquire(ring.write), count = w - r;
    if (!count || count > capacity) return false;
    packet = ring.packets[r & (capacity - 1)]; publish(ring.read, r + 1); return true;
}

class Mapping
{
public:
    Mapping() = default;
    ~Mapping();
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    bool create(const std::wstring& name, DWORD routerPid);
    // Caller independently verifies this exact worker HANDLE's outer-job
    // membership. This API checks liveness/PID/creation identity, not a sandbox.
    bool open(const std::wstring& name, DWORD expectedRouterPid, DWORD expectedWorkerPid, HANDLE verifiedWorker);
    bool close() noexcept; // Server publishes ready2; client only unmaps/closes.
    DWORD error() const noexcept { return lastError; }
    Shared* data = nullptr;
private:
    bool fail(DWORD error) noexcept;
    HANDLE handle = nullptr;
    bool server = false;
    DWORD lastError = ERROR_SUCCESS;
};
// Malformed published state/sequence => INVALID_DATA; bad command target/op/
// value => INVALID_PARAMETER. These helpers never mutate state or advance seq.
DWORD validateSnapshot(const Snapshot&) noexcept;
DWORD validateCommand(const Command&, const Snapshot&, uint64_t previousSequence) noexcept;
}
