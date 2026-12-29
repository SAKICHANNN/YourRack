#include "transport/WorkerControl.h"
#include "transport/ProcessingTimeMeter.h"
#include <objbase.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace aura::control;
namespace aura
{
struct ProcessingTimeMeterTestAccess
{
    static void exhaust(ProcessingTimeMeter& meter) { meter.recordedBlocks = UINT64_MAX; }
};
}
namespace
{
struct Result { std::string name; bool passed; };
std::vector<Result> results;
bool allRecovered = true;
void check(const char* name, bool passed) { results.push_back({name, passed}); }
struct Handle
{
    HANDLE value = nullptr;
    explicit Handle(HANDLE h = nullptr) : value(h) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete; Handle& operator=(const Handle&) = delete;
};
uint64_t created(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{}; if (!GetProcessTimes(process, &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
std::wstring uniqueName()
{
    GUID id{}; wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, 40)) return {};
    return L"Local\\AuraControlTest-" + std::to_wstring(GetCurrentProcessId()) + L"-" + text;
}
bool gone(const std::wstring& name)
{
    Handle handle(OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str()));
    return !handle.value && GetLastError() == ERROR_FILE_NOT_FOUND;
}
Snapshot state()
{
    Snapshot s{}; s.revision = 1; s.laneCount = 2; s.flags = 1;
    std::memcpy(s.lanes[0].name, "lane one", 9); s.lanes[0].slotCount = 2;
    std::memcpy(s.lanes[0].slots[0].name, "slot one", 9); s.lanes[0].slots[0].flags = 2;
    std::memcpy(s.lanes[1].name, "lane two", 9); s.lanes[1].slotCount = 1;
    std::memcpy(s.lanes[masterLane].name, "master", 7); s.lanes[masterLane].slotCount = 1;
    return s;
}
void processingTimeCases()
{
    aura::ProcessingTimeMeter meter;
    check("unprepared processing meter is unavailable", meter.read(0).blocks == 0);
    check("processing meter refuses missing rate or counter frequency", !meter.prepare(0, 1000000)
        && !meter.prepare(48000, 0) && !meter.prepare(48000, UINT64_MAX));
    check("processing meter prepares without inventing any measured blocks", meter.prepare(48000, 1000000) && !meter.read(0).blocks);
    meter.record(240, 10000, 11000); auto first = meter.read(11000);
    check("first completed block independently gives one ms of five ms budget", first.blocks == 1
        && first.meanPercent == 20 && first.peakPercent == 20 && first.lastMilliseconds == 1 && first.blockMilliseconds == 5
        && first.completedQpc == 11000);
    meter.record(120, 20000, 21000); const auto second = meter.read(21000);
    const double expected = 20 + (120.0 / (24000 + 120)) * (40 - 20);
    check("recent mean weights elapsed audio frames while peak retains worst ratio", second.blocks == 2
        && std::abs(second.meanPercent - expected) < 1e-12 && second.peakPercent == 40
        && second.lastMilliseconds == 1 && second.blockMilliseconds == 2.5);
    meter.record(240, 22000, 22000); const auto zero = meter.read(22000);
    check("successful zero tick interval is a valid zero duration rather than clock failure", zero.blocks == 3
        && zero.lastMilliseconds == 0 && zero.peakPercent == 40 && zero.meanPercent > 0);
    meter.record(240, 23000, 25000); const auto active = meter.read(25000);
    check("processing timing excludes unsampled idle gaps", active.blocks == 4 && active.lastMilliseconds == 2
        && active.blockMilliseconds == 5 && active.peakPercent == 40);
    check("current timing remains available at the declared freshness boundary", meter.read(1525000).blocks == 4);
    check("completed-block timing expires despite fresh control polling", !meter.read(1525001).blocks
        && !meter.read(1525002).blocks && !meter.read(24000).blocks);
    check("failed control clock query cannot report a healthy prior reading", !meter.read(25000, false).blocks);
    meter.record(240, 26000, 25000);
    check("backward process clock invalidates the displayed measurement", !meter.read(27000).blocks);
    meter.record(240, 27000, 28000, false);
    check("explicit failed QPC sample is not counted as zero processing", !meter.read(28000).blocks);
    meter.record(0, 29000, 30000);
    check("zero frame timing cannot create a budget denominator", !meter.read(30000).blocks);
    meter.record(257, 30000, 31000);
    check("timing rejects frames outside worker packet contract", !meter.read(31000).blocks);
    meter.record(256, 40000, 1040000); const auto spike = meter.read(1040000);
    check("realistic long wall time is reported above one hundred percent without clipping", spike.blocks == 5
        && spike.lastMilliseconds == 1000 && std::abs(spike.blockMilliseconds - 256000.0 / 48000) < 1e-12
        && spike.peakPercent > 18000 && spike.meanPercent > 100);
    aura::ProcessingTimeMeterTestAccess::exhaust(meter); meter.record(256, 1040000, 1041000);
    check("completed block counter overflow is unavailable rather than wrapping", !meter.read(1041000).blocks);
    meter.record(256, 1041000, 1042000);
    check("overflow requires stopped preparation reset", !meter.read(1042000).blocks);
    meter.prepare(96000, 1000000); meter.record(256, 2000000, 2001000); const auto reset = meter.read(2001000);
    check("new worker clock resets count peak mean and nominal block budget", reset.blocks == 1
        && reset.meanPercent == 37.5 && reset.peakPercent == 37.5
        && std::abs(reset.blockMilliseconds - 256000.0 / 96000) < 1e-12);
}
std::string jsonString(const std::string& source)
{
    std::string result = "\""; constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char c : source)
    {
        if (c == '\\' || c == '"') { result += '\\'; result += static_cast<char>(c); }
        else if (c < 32) { result += "\\u00"; result += hex[c >> 4]; result += hex[c & 15]; }
        else result += static_cast<char>(c);
    }
    return result + '"';
}
}
// Optional REPORT_JSON. The sole child mode is this offline test executable,
// returns259 without a mapping/device, and is contained in an owned test job.
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--exit-child") ExitProcess(259);
    if (argc > 2) return 2;
    const DWORD pid = GetCurrentProcessId(); const uint64_t currentCreated = created(GetCurrentProcess());
    processingTimeCases();
    check("setup exact current worker HANDLE creation identity", currentCreated != 0);
    check("fixed control ABI and capacity", sizeof(Shared) == 80640 && sizeof(Command) == 32 && sizeof(Reply) == 9984
        && capacity == 8 && alignof(Shared) == 64 && offsetof(Shared, workerCreated) % 8 == 0);
    check("delta monitor extends protocol without changing existing operation numbers", protocol == 12 && sizeof(ProcessingTimeView) == 48
        && offsetof(Snapshot, processingTime) == 9576 && static_cast<uint32_t>(Op::gainDb) == 1
        && static_cast<uint32_t>(Op::editor) == 7 && static_cast<uint32_t>(Op::save) == 8 && static_cast<uint32_t>(Op::referenceInput) == 9 && static_cast<uint32_t>(Op::rmsMeasure) == 10
        && static_cast<uint32_t>(Op::rmsApply) == 11 && static_cast<uint32_t>(Op::rmsReset) == 12
        && static_cast<uint32_t>(Op::sourceGainDb) == 13 && static_cast<uint32_t>(Op::nodeGainDb) == 14 && static_cast<uint32_t>(Op::loudnessMeasure) == 15
        && static_cast<uint32_t>(Op::channelAudition) == 16 && static_cast<uint32_t>(Op::hostMix) == 17
        && static_cast<uint32_t>(Op::differenceAudition) == 18);
    check("native editor identity is lossless trivial storage", sizeof(EditorHost) == 56 && sizeof(EditorSurface) == 56
        && offsetof(Shared, editorHost) == 80576 && offsetof(EditorHost, ownerCreated) == 8);
    EditorHost editorIdentity{}; editorIdentity.hwnd = (uint64_t(1) << 53) + 3;
    editorIdentity.ownerCreated = UINT64_MAX - 3;
    const auto copiedIdentity = editorIdentity;
    check("editor native handles and creation time retain all integer bits", copiedIdentity.hwnd == (uint64_t(1) << 53) + 3
        && copiedIdentity.ownerCreated == UINT64_MAX - 3);
    DWORD beforeHandles = 0, afterHandles = 0; std::string setupError;
    try
    {
    {
        Ring<Command> ring{}; Command out{}; out.sequence = 999;
        check("empty command ring preserves output", !pop(ring, out) && out.sequence == 999);
        bool filled = true;
        for (uint64_t i = 1; i <= capacity; ++i) filled &= push(ring, Command{i, Op::gainDb, 0, 0, -6});
        check("command ring accepts exactly eight entries", filled && acquire(ring.write) == capacity && acquire(ring.read) == 0);
        check("full command ring rejects without overwrite", !push(ring, Command{99, Op::gainDb, 0, 0, 0})
            && acquire(ring.write) == capacity && ring.packets[0].sequence == 1);
        bool ordered = true;
        for (uint64_t i = 1; i <= capacity; ++i) ordered &= pop(ring, out) && out.sequence == i && out.value == -6;
        check("commands preserve FIFO and are consumed once", ordered && !pop(ring, out) && acquire(ring.read) == capacity);
    }
    {
        Ring<Command> ring{}; constexpr uint32_t start = UINT32_MAX - 3;
        publish(ring.read, start); publish(ring.write, start); bool ordered = true;
        for (uint64_t i = 1; i <= capacity; ++i) ordered &= push(ring, Command{i, Op::gainDb, 0, 0, 0});
        check("uint32 wrap still detects a full command ring", ordered && acquire(ring.write) == 4 && !push(ring, Command{}));
        Command out{};
        for (uint64_t i = 1; i <= capacity; ++i) ordered &= pop(ring, out) && out.sequence == i;
        check("uint32 wrap preserves FIFO and empty detection", ordered && acquire(ring.read) == 4 && !pop(ring, out));
    }
    {
        Ring<Command> ring{}; publish(ring.write, capacity + 1); Command out{}; out.sequence = 123;
        check("corrupt command distance cannot expose or overwrite a packet", !pop(ring, out) && out.sequence == 123
            && !push(ring, Command{}) && acquire(ring.read) == 0 && acquire(ring.write) == capacity + 1);
    }
    {
        Ring<Reply> ring{}; Reply telemetry{}; telemetry.state = state(); bool filled = true;
        for (uint64_t i = 1; i <= capacity; ++i) { telemetry.state.revision = i; filled &= push(ring, telemetry); }
        Reply ack{}; ack.sequence = 1; ack.state = state(); ack.state.revision = 99;
        check("full reply ring refuses ack without losing telemetry", filled && !push(ring, ack) && ring.packets[0].state.revision == 1);
        Reply out{}; bool ordered = true;
        for (uint64_t i = 1; i <= capacity; ++i) ordered &= pop(ring, out) && out.sequence == 0 && out.state.revision == i;
        check("draining telemetry releases capacity for exact command ack", ordered && push(ring, ack) && pop(ring, out)
            && out.sequence == 1 && out.state.revision == 99 && !pop(ring, out));
    }
    {
        Ring<Reply> ring{}; constexpr uint32_t start = UINT32_MAX - 2;
        publish(ring.read, start); publish(ring.write, start); bool ordered = true; Reply packet{}, out{};
        for (uint64_t i = 1; i <= capacity; ++i) { packet.sequence = i; ordered &= push(ring, packet); }
        for (uint64_t i = 1; i <= capacity; ++i) ordered &= pop(ring, out) && out.sequence == i;
        check("reply ring also preserves uint32 counter wrap", ordered && acquire(ring.read) == 5 && acquire(ring.write) == 5 && !pop(ring, out));
    }
    {
        Ring<Command> ring{}; constexpr uint64_t total = 2000; std::atomic<bool> failed{false};
        const auto deadline = GetTickCount64() + 3000;
        std::thread producer([&]
        {
            for (uint64_t i = 1; i <= total; ++i)
            {
                const Command command{i, Op::gainDb, 0, 0, double(i % 20) - 6};
                while (!push(ring, command))
                { if (GetTickCount64() >= deadline || failed.load()) { failed.store(true); return; } std::this_thread::yield(); }
            }
        });
        std::thread consumer([&]
        {
            for (uint64_t i = 1; i <= total; ++i)
            {
                Command command{};
                while (!pop(ring, command))
                { if (GetTickCount64() >= deadline || failed.load()) { failed.store(true); return; } std::this_thread::yield(); }
                if (command.sequence != i || command.op != Op::gainDb || command.lane || command.slot || command.value != double(i % 20) - 6)
                { failed.store(true); return; }
            }
        });
        producer.join(); consumer.join();
        check("two threads transfer 2000 complete command payloads with Interlocked ordering", !failed.load()
            && acquire(ring.read) == total && acquire(ring.write) == total);
    }
    const auto validState = state();
    check("valid bounded graph snapshot", validateSnapshot(validState) == 0);
    auto invalidSnapshot = [&](const char* name, auto mutate)
    { auto invalid = validState; mutate(invalid); check(name, validateSnapshot(invalid) == ERROR_INVALID_DATA); };
    invalidSnapshot("processing time NaN rejected", [](auto& s) { s.processingTime.meanPercent = std::numeric_limits<double>::quiet_NaN(); });
    invalidSnapshot("processing time infinity rejected", [](auto& s) { s.processingTime.peakPercent = std::numeric_limits<double>::infinity(); });
    invalidSnapshot("processing time negative duration rejected", [](auto& s) { s.processingTime.lastMilliseconds = -1; });
    invalidSnapshot("processing time unavailable requires all zero fields", [](auto& s) { s.processingTime.blockMilliseconds = 5; });
    invalidSnapshot("processing time measured blocks require a positive block budget", [](auto& s) { s.processingTime.blocks = 1; });
    invalidSnapshot("processing time block budget obeys worker frames and supported minimum rate", [](auto& s) { s.processingTime = {1, 1, 1, 32.01, 1, 10000}; });
    invalidSnapshot("measured processing time requires a completion timestamp", [](auto& s) { s.processingTime = {1, 1, 1, 5, 1, 0}; });
    invalidSnapshot("processing completion counter must fit the native QPC range", [](auto& s) { s.processingTime = {1, 1, 1, 5, 1, UINT64_MAX}; });
    invalidSnapshot("unavailable processing time clears its completion timestamp", [](auto& s) { s.processingTime.completedQpc = 10000; });
    {
        auto measured = validState; measured.processingTime = {150, 250000, 12500, 5, 32, 10000};
        check("processing wall time above one hundred percent remains valid telemetry", validateSnapshot(measured) == 0);
        measured.processingTime = {0, 0, 0, 5, 1, 10000};
        check("successful zero wall duration remains distinct from unavailable telemetry", validateSnapshot(measured) == 0);
    }
    invalidSnapshot("snapshot revision zero rejected", [](auto& s) { s.revision = 0; });
    invalidSnapshot("snapshot lane count zero rejected", [](auto& s) { s.laneCount = 0; });
    invalidSnapshot("snapshot lane count above eight rejected", [](auto& s) { s.laneCount = 9; });
    invalidSnapshot("snapshot latency above bound rejected", [](auto& s) { s.latency = maximumLatency + 1; });
    invalidSnapshot("snapshot unknown global flags rejected", [](auto& s) { s.flags = 16; });
    invalidSnapshot("snapshot input peak NaN rejected", [](auto& s) { s.inputPeak = std::numeric_limits<float>::quiet_NaN(); });
    invalidSnapshot("snapshot output peak negative rejected", [](auto& s) { s.outputPeak = -.1f; });
    invalidSnapshot("snapshot output peak infinity rejected", [](auto& s) { s.outputPeak = std::numeric_limits<float>::infinity(); });
    invalidSnapshot("RMS unknown phase rejected", [](auto& s) { s.rms.phase = 5; });
    invalidSnapshot("RMS unknown issue rejected", [](auto& s) { s.rms.issue = 9; });
    invalidSnapshot("RMS nonfinite energy rejected", [](auto& s) { s.rms.wetRms = std::numeric_limits<double>::quiet_NaN(); });
    invalidSnapshot("RMS nonfinite difference rejected", [](auto& s) { s.rms.differenceDb = std::numeric_limits<double>::infinity(); });
    invalidSnapshot("RMS boost rejected", [](auto& s) { s.rms.wetTrimDb = .01f; });
    invalidSnapshot("RMS attenuation beyond twelve rejected", [](auto& s) { s.rms.referenceTrimDb = -12.01f; });
    invalidSnapshot("delta and aligned reference cannot both be active", [](auto& s) { s.flags |= comparisonAuditionFlags; });
    invalidSnapshot("delta and channel audition cannot both be active",
        [](auto& s) { s.flags |= differenceAuditionFlag; s.lanes[0].flags |= channelAuditionFlag; });
    invalidSnapshot("lane gain below minus sixty rejected", [](auto& s) { s.lanes[0].gainDb = -60.01f; });
    invalidSnapshot("lane pan outside range rejected", [](auto& s) { s.lanes[0].pan = 1.01f; });
    invalidSnapshot("lane peak NaN rejected", [](auto& s) { s.lanes[0].peak = std::numeric_limits<float>::quiet_NaN(); });
    invalidSnapshot("lane unknown flags rejected", [](auto& s) { s.lanes[0].flags = 4; });
    invalidSnapshot("lane slot count above eight rejected", [](auto& s) { s.lanes[0].slotCount = 9; });
    invalidSnapshot("lane latency above bound rejected", [](auto& s) { s.lanes[0].latency = maximumLatency + 1; });
    invalidSnapshot("lane name without bounded terminator rejected", [](auto& s) { std::memset(s.lanes[0].name, 'x', nameBytes); });
    invalidSnapshot("slot name without bounded terminator rejected", [](auto& s) { std::memset(s.lanes[0].slots[0].name, 'x', nameBytes); });
    invalidSnapshot("slot unknown flags rejected", [](auto& s) { s.lanes[0].slots[0].flags = 8; });
    invalidSnapshot("slot host mix NaN rejected", [](auto& s) { s.lanes[0].slots[0].hostMix = std::numeric_limits<float>::quiet_NaN(); });
    invalidSnapshot("slot host mix above unity rejected", [](auto& s) { s.lanes[0].slots[0].hostMix = 1.01f; });
    invalidSnapshot("slot latency above bound rejected", [](auto& s) { s.lanes[0].slots[0].latency = maximumLatency + 1; });
    invalidSnapshot("fixed master snapshot is validated even with two actual lanes", [](auto& s) { s.lanes[masterLane].peak = -1; });
    {
        auto edge = validState; edge.laneCount = maxLanes; edge.latency = maximumLatency; edge.flags = 3;
        edge.inputPeak = 2; edge.outputPeak = 3; edge.lanes[0].gainDb = -60; edge.lanes[1].gainDb = 18;
        edge.lanes[0].pan = -1; edge.lanes[1].pan = 1; edge.lanes[0].slotCount = maxSlots;
        edge.lanes[0].flags = 3; edge.lanes[0].slots[0].flags = 7; edge.lanes[0].slots[0].latency = maximumLatency;
        edge.lanes[0].name[nameBytes - 1] = 0;
        check("snapshot inclusive boundaries and finite unclamped peaks accepted", validateSnapshot(edge) == 0);
    }
    auto commandCase = [&](const char* name, Command command, DWORD expected, uint64_t previous = 0)
    { check(name, validateCommand(command, validState, previous) == expected); };
    commandCase("first finite lane gain command accepted", {1, Op::gainDb, 0, 0, -6}, 0);
    commandCase("gain lower boundary accepted", {1, Op::gainDb, 0, 0, -60}, 0);
    commandCase("gain upper boundary accepted", {1, Op::gainDb, masterLane, 0, 18}, 0);
    commandCase("pan lower boundary accepted", {1, Op::pan, 1, 0, -1}, 0);
    commandCase("pan upper boundary accepted", {1, Op::pan, 0, 0, 1}, 0);
    commandCase("mute false accepted on master", {1, Op::mute, masterLane, 0, 0}, 0);
    commandCase("solo true accepted on actual lane", {1, Op::solo, 0, 0, 1}, 0);
    commandCase("existing serial bypass target accepted", {1, Op::bypass, 0, 1, 1}, 0);
    commandCase("existing master editor target accepted", {1, Op::editor, masterLane, 0, 1}, 0);
    commandCase("aligned reference input Boolean accepted", {1, Op::referenceInput, masterLane, 0, 1}, 0);
    commandCase("aligned reference rejects lane target", {1, Op::referenceInput, 0, 0, 1}, ERROR_INVALID_PARAMETER);
    commandCase("aligned reference rejects nonzero slot", {1, Op::referenceInput, masterLane, 1, 1}, ERROR_INVALID_PARAMETER);
    commandCase("aligned reference rejects fractional selection", {1, Op::referenceInput, masterLane, 0, .5}, ERROR_INVALID_PARAMETER);
    commandCase("delta audition is a Boolean master control", {1, Op::differenceAudition, masterLane, 0, 1}, ERROR_SUCCESS);
    commandCase("delta audition rejects channel target", {1, Op::differenceAudition, 0, 0, 1}, ERROR_INVALID_PARAMETER);
    commandCase("global protection Boolean accepted", {1, Op::protection, masterLane, 0, 1}, 0);
    for (const auto op : {Op::rmsMeasure, Op::rmsApply, Op::rmsReset})
    {
        commandCase("RMS operation accepts master zero payload", {1, op, masterLane, 0, 0}, 0);
        commandCase("RMS operation rejects lane", {1, op, 0, 0, 0}, ERROR_INVALID_PARAMETER);
        commandCase("RMS operation rejects slot", {1, op, masterLane, 1, 0}, ERROR_INVALID_PARAMETER);
        commandCase("RMS operation rejects nonzero payload", {1, op, masterLane, 0, 1}, ERROR_INVALID_PARAMETER);
    }
    commandCase("loudness measure-only master command", {1, Op::loudnessMeasure, masterLane, 0, 0}, ERROR_SUCCESS);
    commandCase("loudness measure-and-apply master command", {1, Op::loudnessMeasure, masterLane, 0, 1}, ERROR_SUCCESS);
    commandCase("loudness measure-and-apply rejects a lane", {1, Op::loudnessMeasure, 0, 0, 1}, ERROR_INVALID_PARAMETER);
    commandCase("loudness measure-and-apply rejects a slot", {1, Op::loudnessMeasure, masterLane, 1, 1}, ERROR_INVALID_PARAMETER);
    commandCase("loudness measure rejects fractional intent", {1, Op::loudnessMeasure, masterLane, 0, .5}, ERROR_INVALID_PARAMETER);
    commandCase("save accepts only fixed master zero payload", {1, Op::save, masterLane, 0, 0}, 0);
    commandCase("save rejects actual lane target", {1, Op::save, 0, 0, 0}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects nonexistent lane target", {1, Op::save, maxLanes + 1, 0, 0}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects nonzero slot", {1, Op::save, masterLane, 1, 0}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects oversized slot", {1, Op::save, masterLane, UINT32_MAX, 0}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects nonzero positive value", {1, Op::save, masterLane, 0, 1}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects nonzero negative value", {1, Op::save, masterLane, 0, -1}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects NaN payload", {1, Op::save, masterLane, 0, std::numeric_limits<double>::quiet_NaN()}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects infinity payload", {1, Op::save, masterLane, 0, std::numeric_limits<double>::infinity()}, ERROR_INVALID_PARAMETER);
    commandCase("save rejects zero sequence", {0, Op::save, masterLane, 0, 0}, ERROR_INVALID_DATA);
    commandCase("save rejects future sequence", {2, Op::save, masterLane, 0, 0}, ERROR_INVALID_DATA);
    commandCase("save rejects duplicate sequence", {1, Op::save, masterLane, 0, 0}, ERROR_INVALID_DATA, 1);
    commandCase("save accepts final uint64 sequence without wrapping", {UINT64_MAX, Op::save, masterLane, 0, 0}, 0, UINT64_MAX - 1);
    {
        Ring<Command> ring{}; const auto before = validState;
        bool queued = push(ring, Command{1, Op::gainDb, 0, 0, -6})
            && push(ring, Command{2, Op::editor, 0, 0, 1}) && push(ring, Command{3, Op::save, masterLane, 0, 0});
        Command command{}; uint64_t sequence = 0; bool ordered = queued;
        for (const auto op : {Op::gainDb, Op::editor, Op::save})
            ordered &= pop(ring, command) && command.op == op && validateCommand(command, validState, sequence++) == 0;
        check("save command follows prior gain and editor intents in FIFO", ordered && sequence == 3 && !pop(ring, command));
        check("save validation does not mutate graph snapshot", std::memcmp(&validState, &before, sizeof(Snapshot)) == 0);
    }
    commandCase("sequence zero rejected", {0, Op::gainDb, 0, 0, 0}, ERROR_INVALID_DATA);
    commandCase("future sequence rejected", {2, Op::gainDb, 0, 0, 0}, ERROR_INVALID_DATA);
    commandCase("duplicate sequence rejected", {1, Op::gainDb, 0, 0, 0}, ERROR_INVALID_DATA, 1);
    commandCase("sequence overflow cannot start a new epoch", {0, Op::gainDb, 0, 0, 0}, ERROR_INVALID_DATA, UINT64_MAX);
    commandCase("last nonzero sequence before overflow remains legal", {UINT64_MAX, Op::gainDb, 0, 0, 0}, 0, UINT64_MAX - 1);
    commandCase("unknown command operation rejected", {1, static_cast<Op>(99), 0, 0, 0}, ERROR_INVALID_PARAMETER);
    commandCase("missing lane rejected without indexing", {1, Op::gainDb, 2, 0, 0}, ERROR_INVALID_PARAMETER);
    commandCase("lane above master index rejected without indexing", {1, Op::gainDb, UINT32_MAX, 0, 0}, ERROR_INVALID_PARAMETER);
    commandCase("processed source trim accepts bounded gain", {1, Op::sourceGainDb, masterLane, 0, -6}, 0);
    commandCase("processed source trim rejects ordinary lane", {1, Op::sourceGainDb, 0, 0, -6}, ERROR_INVALID_PARAMETER);
    commandCase("processed source trim rejects nonzero slot", {1, Op::sourceGainDb, masterLane, 1, -6}, ERROR_INVALID_PARAMETER);
    commandCase("machine trim targets existing processor", {1, Op::nodeGainDb, 0, 0, -3}, 0);
    commandCase("machine trim rejects missing processor", {1, Op::nodeGainDb, 0, 2, -3}, ERROR_INVALID_PARAMETER);
    commandCase("machine trim rejects nonfinite gain", {1, Op::nodeGainDb, 0, 0, std::numeric_limits<double>::quiet_NaN()}, ERROR_INVALID_PARAMETER);
    commandCase("HOST MIX dry boundary accepted", {1, Op::hostMix, 0, 0, 0}, 0);
    commandCase("HOST MIX wet boundary accepted", {1, Op::hostMix, masterLane, 0, 1}, 0);
    commandCase("HOST MIX missing slot refused", {1, Op::hostMix, 0, 2, .5}, ERROR_INVALID_PARAMETER);
    commandCase("HOST MIX negative refused", {1, Op::hostMix, 0, 0, -.001}, ERROR_INVALID_PARAMETER);
    commandCase("HOST MIX above unity refused", {1, Op::hostMix, 0, 0, 1.001}, ERROR_INVALID_PARAMETER);
    commandCase("HOST MIX nonfinite refused", {1, Op::hostMix, 0, 0, std::numeric_limits<double>::infinity()}, ERROR_INVALID_PARAMETER);
    commandCase("gain NaN rejected", {1, Op::gainDb, 0, 0, std::numeric_limits<double>::quiet_NaN()}, ERROR_INVALID_PARAMETER);
    commandCase("gain infinity rejected", {1, Op::gainDb, 0, 0, std::numeric_limits<double>::infinity()}, ERROR_INVALID_PARAMETER);
    commandCase("gain outside lower range rejected", {1, Op::gainDb, 0, 0, -60.001}, ERROR_INVALID_PARAMETER);
    commandCase("gain outside upper range rejected", {1, Op::gainDb, 0, 0, 18.001}, ERROR_INVALID_PARAMETER);
    commandCase("pan outside range rejected", {1, Op::pan, 0, 0, 1.001}, ERROR_INVALID_PARAMETER);
    commandCase("master pan unsupported and rejected", {1, Op::pan, masterLane, 0, 0}, ERROR_INVALID_PARAMETER);
    commandCase("master solo unsupported and rejected", {1, Op::solo, masterLane, 0, 1}, ERROR_INVALID_PARAMETER);
    commandCase("non-Boolean toggle rejected", {1, Op::mute, 0, 0, .5}, ERROR_INVALID_PARAMETER);
    commandCase("negative Boolean toggle rejected", {1, Op::protection, masterLane, 0, -1}, ERROR_INVALID_PARAMETER);
    commandCase("missing bypass slot rejected", {1, Op::bypass, 0, 2, 1}, ERROR_INVALID_PARAMETER);
    commandCase("oversized editor slot rejected", {1, Op::editor, 0, UINT32_MAX, 1}, ERROR_INVALID_PARAMETER);
    commandCase("editor non-Boolean state rejected", {1, Op::editor, 0, 0, 2}, ERROR_INVALID_PARAMETER);
    {
        auto invalid = validState; invalid.lanes[0].slotCount = UINT32_MAX;
        const auto before = validState; const Command command{1, Op::gainDb, 0, 0, 0};
        check("malformed graph is rejected before target mutation", validateCommand(command, invalid, 0) == ERROR_INVALID_DATA
            && std::memcmp(&validState, &before, sizeof(Snapshot)) == 0);
    }
    {
        Mapping mapping;
        check("non-Local mapping name rejected", !mapping.create(L"Global\\AuraControlTest", pid) && mapping.error() == ERROR_INVALID_PARAMETER && !mapping.data);
        check("embedded NUL mapping name rejected", !mapping.create(std::wstring(L"Local\\name\0suffix", 17), pid) && !mapping.data);
        check("zero router identity rejected before create", !mapping.create(uniqueName(), 0) && mapping.error() == ERROR_INVALID_PARAMETER && !mapping.data);
    }
    {
        const auto name = uniqueName(); Mapping server, client; check("setup unique server control mapping", server.create(name, pid));
        if (!server.data) throw std::runtime_error("server mapping setup Win32=" + std::to_string(server.error()));
        check("server publishes complete immutable header before ready1", acquire(server.data->ready) == 1 && server.data->signature == magic
            && server.data->protocol == protocol && server.data->bytes == sizeof(Shared) && server.data->routerPid == pid
            && server.data->workerPid == pid && server.data->workerCreated == currentCreated && !acquire(server.data->clientPid));
        Mapping collision;
        check("existing named mapping collision never initializes foreign state", !collision.create(name, pid) && collision.error() == ERROR_ALREADY_EXISTS
            && !collision.data && acquire(server.data->ready) == 1 && !acquire(server.data->clientPid));
        Reply telemetry{}; telemetry.state = validState; check("server can publish telemetry before client attach", push(server.data->replies, telemetry));
        check("exact current HANDLE can attach one desktop client", client.open(name, pid, pid, GetCurrentProcess()) && client.data != server.data
            && acquire(server.data->clientPid) == pid && acquire(client.data->replies.write) == 1 && acquire(client.data->replies.read) == 0);
        if (!client.data) throw std::runtime_error("client mapping setup Win32=" + std::to_string(client.error()));
        Reply observed{}; check("telemetry sequence zero and snapshot preserved across mapped views", pop(client.data->replies, observed)
            && observed.sequence == 0 && validateSnapshot(observed.state) == 0 && observed.state.revision == 1);
        const Command command{1, Op::gainDb, 0, 0, -6}; Command received{};
        check("command transfer preserves exact sequence and payload", push(client.data->commands, command) && pop(server.data->commands, received)
            && received.sequence == 1 && received.value == -6 && validateCommand(received, validState, 0) == 0);
        Reply ack{}; ack.sequence = received.sequence; ack.state = validState; ack.state.revision = 2; ack.state.lanes[0].gainDb = -6;
        check("command acknowledgement and resulting state preserved", push(server.data->replies, ack) && pop(client.data->replies, observed)
            && observed.sequence == 1 && observed.error == 0 && observed.state.revision == 2 && observed.state.lanes[0].gainDb == -6);
        const Command save{2, Op::save, masterLane, 0, 0};
        check("save fixed payload transfers through actual mapped views", push(client.data->commands, save)
            && pop(server.data->commands, received) && received.sequence == 2 && received.op == Op::save
            && received.lane == masterLane && received.slot == 0 && received.value == 0 && validateCommand(received, validState, 1) == 0);
        ack.sequence = received.sequence; ack.error = ERROR_WRITE_FAULT; ack.state.revision = 3;
        check("save failure acknowledgement preserves exact sequence and Win32 reason", push(server.data->replies, ack)
            && pop(client.data->replies, observed) && observed.sequence == 2 && observed.error == ERROR_WRITE_FAULT
            && observed.state.revision == 3 && !pop(client.data->replies, observed));
        check("server close publishes ready2 to existing client", server.close() && !server.data && acquire(client.data->ready) == 2
            && client.data->workerCreated == currentCreated && acquire(client.data->clientPid) == pid);
        Mapping closed;
        check("closed server cannot be newly attached", !closed.open(name, pid, pid, GetCurrentProcess()) && closed.error() == ERROR_INVALID_DATA && !closed.data);
        const bool recovered = client.close() && !client.data && gone(name); allRecovered &= recovered;
        check("both mapped views and handles release named object", recovered);
    }
    {
        const auto name = uniqueName(); Mapping server, first, second;
        check("setup single-client lifetime mapping", server.create(name, pid));
        if (!server.data) throw std::runtime_error("lifetime server setup Win32=" + std::to_string(server.error()));
        check("setup first lifetime client", first.open(name, pid, pid, GetCurrentProcess()));
        if (!first.data) throw std::runtime_error("lifetime client setup Win32=" + std::to_string(first.error()));
        push(first.data->commands, Command{1, Op::mute, 0, 0, 1}); const auto written = acquire(server.data->commands.write);
        check("client close leaves ready claim and queue intact", first.close() && acquire(server.data->ready) == 1
            && acquire(server.data->clientPid) == pid && acquire(server.data->commands.write) == written && acquire(server.data->commands.read) == 0);
        check("same PID cannot reconnect to claimed worker lifetime", !second.open(name, pid, pid, GetCurrentProcess()) && second.error() == ERROR_BUSY
            && !second.data && acquire(server.data->ready) == 1 && acquire(server.data->commands.write) == written);
        const bool recovered = server.close() && gone(name); allRecovered &= recovered; check("single-client lifetime mapping recovered", recovered);
    }
    {
        const auto name = uniqueName(); Mapping server, a, b; check("setup CAS contention mapping", server.create(name, pid));
        if (!server.data) throw std::runtime_error("contention server setup Win32=" + std::to_string(server.error()));
        bool attachedA = false, attachedB = false;
        std::thread one([&] { attachedA = a.open(name, pid, pid, GetCurrentProcess()); });
        std::thread two([&] { attachedB = b.open(name, pid, pid, GetCurrentProcess()); }); one.join(); two.join();
        check("concurrent CAS attach produces exactly one successful client", attachedA != attachedB
            && (attachedA ? b.error() : a.error()) == ERROR_BUSY && acquire(server.data->clientPid) == pid && acquire(server.data->ready) == 1);
        const bool recovered = a.close() && b.close() && server.close() && gone(name); allRecovered &= recovered; check("CAS contention mapping recovered", recovered);
    }
    {
        const auto name = uniqueName(); Mapping server; check("setup header rejection mapping", server.create(name, pid));
        if (!server.data) throw std::runtime_error("header server setup Win32=" + std::to_string(server.error()));
        auto rejected = [&](const char* label, auto mutate, auto restore)
        {
            mutate(*server.data); Mapping client;
            check(label, !client.open(name, pid, pid, GetCurrentProcess()) && client.error() == ERROR_INVALID_DATA && !client.data && !acquire(server.data->clientPid));
            restore(*server.data);
        };
        rejected("wrong header magic rejected before claim", [](auto& s) { s.signature ^= 1; }, [](auto& s) { s.signature = magic; });
        rejected("old protocol3 peer rejected before client claim", [](auto& s) { s.protocol = 3; }, [](auto& s) { s.protocol = protocol; });
        rejected("old protocol8 peer rejected before client claim", [](auto& s) { s.protocol = 8; }, [](auto& s) { s.protocol = protocol; });
        rejected("old protocol1 peer rejected before client claim", [](auto& s) { s.protocol = 1; }, [](auto& s) { s.protocol = protocol; });
        rejected("future protocol peer rejected before client claim", [](auto& s) { s.protocol = protocol + 1; }, [](auto& s) { s.protocol = protocol; });
        rejected("undersized advertised header rejected before claim", [](auto& s) { s.bytes = sizeof(Shared) - 1; }, [](auto& s) { s.bytes = sizeof(Shared); });
        rejected("oversized advertised header rejected before claim", [](auto& s) { s.bytes = sizeof(Shared) + 1; }, [](auto& s) { s.bytes = sizeof(Shared); });
        rejected("wrong header router PID rejected before claim", [](auto& s) { ++s.routerPid; }, [pid](auto& s) { s.routerPid = pid; });
        rejected("wrong header worker PID rejected before claim", [](auto& s) { ++s.workerPid; }, [pid](auto& s) { s.workerPid = pid; });
        rejected("wrong worker creation time rejected before claim", [](auto& s) { ++s.workerCreated; }, [currentCreated](auto& s) { s.workerCreated = currentCreated; });
        rejected("nonzero reserved protocol word rejected", [](auto& s) { s.reserved = 1; }, [](auto& s) { s.reserved = 0; });
        rejected("unpublished header rejected before claim", [](auto& s) { publish(s.ready, 0); }, [](auto& s) { publish(s.ready, 1); });
        rejected("closed ready2 header rejected before claim", [](auto& s) { publish(s.ready, 2); }, [](auto& s) { publish(s.ready, 1); });
        rejected("unknown ready value rejected before claim", [](auto& s) { publish(s.ready, 3); }, [](auto& s) { publish(s.ready, 1); });
        Mapping wrongRouter, wrongWorker, wrongHandle;
        check("caller wrong router PID rejected before claim", !wrongRouter.open(name, pid + 1, pid, GetCurrentProcess()) && wrongRouter.error() == ERROR_INVALID_DATA);
        check("caller wrong worker PID rejected before claim", !wrongWorker.open(name, pid, pid + 1, GetCurrentProcess()) && wrongWorker.error() == ERROR_INVALID_DATA);
        check("non-process HANDLE rejected before mapping claim", !wrongHandle.open(name, pid, pid, GetCurrentThread()) && wrongHandle.error() == ERROR_INVALID_HANDLE
            && !acquire(server.data->clientPid));
        const bool recovered = server.close() && gone(name); allRecovered &= recovered; check("header rejection mapping recovered", recovered);
    }
    {
        const auto name = uniqueName(); Handle raw(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, name.c_str()));
        check("setup physically undersized mapping", raw.value != nullptr); Mapping client;
        check("full ABI view rejects physically undersized section before header access", !client.open(name, pid, pid, GetCurrentProcess())
            && !client.data && client.error() != 0);
    }
    {
        wchar_t executable[32768]{}; const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
        Handle job(CreateJobObjectW(nullptr, nullptr)); JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        bool setup = length && length < 32768 && job.value && SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        std::wstring command = L"\"" + std::wstring(executable) + L"\" --exit-child";
        setup = setup && CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &child);
        Handle process(child.hProcess), thread(child.hThread);
        if (setup) setup = AssignProcessToJobObject(job.value, process.value) && ResumeThread(thread.value) != static_cast<DWORD>(-1);
        check("setup real retained exited worker HANDLE", setup);
        if (!setup && process.value) TerminateProcess(process.value, 99); // Own never-resumed test child only.
        const DWORD wait = process.value ? WaitForSingleObject(process.value, 2000) : WAIT_FAILED; DWORD exit = 0;
        check("actual exit259 is terminal by retained process HANDLE", setup && wait == WAIT_OBJECT_0 && GetExitCodeProcess(process.value, &exit) && exit == 259);
        const auto name = uniqueName(); Mapping server, client; check("setup exited-HANDLE rejection mapping", server.create(name, pid));
        check("exited exact HANDLE cannot attach even with terminal code259", setup && !client.open(name, pid, child.dwProcessId, process.value)
            && client.error() == ERROR_PROCESS_ABORTED && !client.data && server.data && !acquire(server.data->clientPid));
        if (wait != WAIT_OBJECT_0 && job.value) TerminateJobObject(job.value, 99);
        const bool recovered = server.close() && gone(name) && process.value && WaitForSingleObject(process.value, 1000) == WAIT_OBJECT_0;
        allRecovered &= recovered; check("exited worker and control mapping recovered", recovered);
    }
    const bool measured = GetProcessHandleCount(GetCurrentProcess(), &beforeHandles);
    bool repeated = true;
    for (int i = 0; i < 12; ++i)
    {
        const auto name = uniqueName(); Mapping server, client;
        repeated &= server.create(name, pid) && client.open(name, pid, pid, GetCurrentProcess()) && client.close() && server.close() && gone(name);
    }
    allRecovered &= repeated;
    check("twelve fresh mapping lifetimes reclaimed", repeated);
    check("warmed repeated mappings have no HANDLE growth", measured && GetProcessHandleCount(GetCurrentProcess(), &afterHandles) && afterHandles == beforeHandles);
    check("all exercised mappings and owned test child reclaimed", allRecovered);
    }
    catch (const std::exception& error)
    {
        allRecovered = false; setupError = error.what();
        check("protocol setup failure preserves remaining qualification gap", false);
    }
    int failures = 0; std::string json = "{\"suite\":\"worker control protocol\",\"hardwareOpened\":false,\"sharedBytes\":" + std::to_string(sizeof(Shared));
    json += ",\"count\":" + std::to_string(results.size()) + ",\"beforeHandles\":" + std::to_string(beforeHandles) + ",\"afterHandles\":" + std::to_string(afterHandles);
    json += ",\"allRecovered\":" + std::string(allRecovered ? "true" : "false") + ",\"setupError\":" + jsonString(setupError) + ",\"cases\":[";
    for (size_t i = 0; i < results.size(); ++i)
    {
        const auto& result = results[i]; failures += !result.passed; if (i) json += ',';
        json += "{\"name\":" + jsonString(result.name) + ",\"passed\":" + (result.passed ? "true" : "false") + '}';
        std::cout << (result.passed ? "PASS " : "FAIL ") << result.name << '\n';
    }
    json += "],\"failed\":" + std::to_string(failures) + "}\n"; std::cout << json;
    bool saved = true;
    if (argc == 2) { std::ofstream file(std::filesystem::path(argv[1]), std::ios::binary); file << json; saved = bool(file); }
    return saved && !failures ? 0 : 1;
}
