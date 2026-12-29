#include "transport/WorkerInputReady.h"
#include "transport/WorkerProcess.h"
#include "transport/DeadlinePipeline.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

using namespace aura::transport;
namespace
{
struct Handle
{
    HANDLE value = nullptr;
    explicit Handle(HANDLE h = nullptr) : value(h) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
template<class F> bool await(F predicate, DWORD timeout = 3000)
{
    const auto end = GetTickCount64() + timeout;
    do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() < end);
    return predicate();
}
Packet packet(uint64_t sequence)
{
    Packet p; p.sequence = sequence; p.count = frames;
    for (uint32_t i = 0; i < frames; ++i)
    { p.audio[0][i] = float(i + sequence) / 2048; p.audio[1][i] = -p.audio[0][i]; }
    return p;
}
bool eventGone(const std::wstring& name)
{
    Handle event(OpenEventW(SYNCHRONIZE, FALSE, workerInputReadyName(name).c_str()));
    return !event.value && GetLastError() == ERROR_FILE_NOT_FOUND;
}
// Console-only owned child: exact production owner/mapping/event publication,
// deterministic empty->wait gap, then packet echo. No JUCE, GUI or endpoints.
int child(const std::wstring& name)
{
    Mapping map;
    if (!map.open(name, false) || !unpreparedDeclaration(*map.data)) return 3;
    Handle ready(OpenEventW(SYNCHRONIZE, FALSE, workerInputReadyName(name).c_str()));
    Handle empty(CreateEventW(nullptr, TRUE, FALSE, (name + L"-TestEmpty").c_str()));
    Handle release(CreateEventW(nullptr, TRUE, FALSE, (name + L"-TestRelease").c_str()));
    Handle observed(CreateEventW(nullptr, TRUE, FALSE, (name + L"-TestObserved").c_str()));
    if (!ready.value || !empty.value || !release.value || !observed.value) return 12;
    auto& s = *map.data;
    s.preparedSampleRate = s.sampleRate; s.historyKind = HistoryKind::finite;
    InterlockedExchange(&s.ready, 1);
    Packet input;
    if (pop(s.input, input)) return 7;
    SetEvent(empty.value); // Parent publishes while this child has observed empty.
    const auto deadline = GetTickCount64() + 3000;
    while (!acquire(s.stop) && WaitForSingleObject(release.value, 10) == WAIT_TIMEOUT)
        if (GetTickCount64() >= deadline) return 13;
    if (!acquire(s.stop))
    {
        if (waitWorkerInput(ready.value) != WorkerInputWait::signalled) return 14;
        SetEvent(observed.value);
    }
    uint64_t previous = 0;
    while (!acquire(s.stop))
    {
        if (!pop(s.input, input))
        {
            if (waitWorkerInput(ready.value) == WorkerInputWait::failed) return 12;
            continue;
        }
        if (!input.count || input.count > frames || input.sequence != previous + 1 || input.flags) return 7;
        previous = input.sequence;
        if (!push(s.output, input)) return 8;
    }
    InterlockedExchange(&s.ready, 0); return 0;
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]).rfind(L"Local\\AuraDsp-", 0) == 0) return child(argv[1]);
    if (argc != 2) return 2;
    struct Result { std::string name; bool passed; };
    std::vector<Result> results;
    auto check = [&](const char* name, bool passed) { results.push_back({name, passed}); };
    {
        auto ring = std::make_unique<Ring>();
        Handle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        check("auto-reset event created non-inheritable", bool(event.value));
        DWORD flags = HANDLE_FLAG_INHERIT;
        check("event HANDLE does not widen inherited child handles", GetHandleInformation(event.value, &flags) && !(flags & HANDLE_FLAG_INHERIT));
        auto invalid = packet(1); invalid.count = 0;
        check("invalid input neither publishes nor signals", !pushWorkerInput(*ring, invalid, event.value)
            && acquire(ring->write) == 0 && WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
        check("bounded empty wait retains usable event", waitWorkerInput(event.value) == WorkerInputWait::timeout);
        const auto a = packet(1), b = packet(2);
        check("two complete packets publish before signal", pushWorkerInput(*ring, a, event.value) && pushWorkerInput(*ring, b, event.value));
        check("coalesced notifications wake once without counting packets", waitWorkerInput(event.value) == WorkerInputWait::signalled
            && WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
        Packet first, second;
        check("authoritative ring drains both packets bit-exactly", pop(*ring, first) && pop(*ring, second)
            && first.sequence == 1 && second.sequence == 2 && first.audio == a.audio && second.audio == b.audio
            && !pop(*ring, first));
        for (uint64_t n = 1; n <= capacity; ++n) push(*ring, packet(n));
        check("full ring does not signal an unpublished packet", !pushWorkerInput(*ring, packet(99), event.value)
            && WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
    }
    {
        const HANDLE closed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool closedOkay = closed && CloseHandle(closed);
        check("invalid event wait is explicit failure", closedOkay && waitWorkerInput(closed) == WorkerInputWait::failed);
        auto shared = std::make_unique<Shared>(); InterlockedExchange(&shared->ready, 1);
        DeadlinePipeline pipeline;
        std::array<std::array<float, frames>, 2> input{}, output{};
        const float* in[]{input[0].data(), input[1].data()}; float* out[]{output[0].data(), output[1].data()};
        check("signal failure latches pipeline after complete publication", closedOkay && pipeline.prepare(*shared, 3, 1, closed)
            && !pipeline.process(in, out) && pipeline.faulted() && acquire(shared->input.write) == 1
            && pipeline.deadlineMisses() == 0);
    }
    {
        const auto executable = std::filesystem::absolute(argv[0]).wstring();
        WorkerProcess owner;
        const bool launched = owner.launch(executable, L"", WorkerProcess::Kind::fixtureProbe, 3000);
        check("production owner creates named event before child", launched && owner.inputReadyEvent() != nullptr
            && await([&] { return owner.poll().phase == WorkerProcess::Phase::ready; }));
        const auto name = owner.mappingName(); const HANDLE borrowed = owner.inputReadyEvent();
        Handle empty(OpenEventW(SYNCHRONIZE, FALSE, (name + L"-TestEmpty").c_str()));
        Handle release(OpenEventW(EVENT_MODIFY_STATE, FALSE, (name + L"-TestRelease").c_str()));
        Handle observed(OpenEventW(SYNCHRONIZE, FALSE, (name + L"-TestObserved").c_str()));
        const bool emptySeen = empty.value && WaitForSingleObject(empty.value, 3000) == WAIT_OBJECT_0;
        check("owned child observed input empty before notification", emptySeen);
        const auto a = packet(1), b = packet(2);
        const bool posted = emptySeen && owner.channel()
            && pushWorkerInput(owner.channel()->input, a, borrowed) && pushWorkerInput(owner.channel()->input, b, borrowed);
        const bool released = release.value && SetEvent(release.value);
        check("publication between empty check and wait remains signalled", posted && released && observed.value
            && WaitForSingleObject(observed.value, 3000) == WAIT_OBJECT_0);
        Packet first, second;
        const bool gotFirst = owner.channel() && await([&] { return pop(owner.channel()->output, first); });
        const bool gotSecond = owner.channel() && await([&] { return pop(owner.channel()->output, second); });
        check("owned child drains coalesced input without PCM or sequence changes", gotFirst && gotSecond
            && first.sequence == 1 && second.sequence == 2 && first.audio == a.audio && second.audio == b.audio);
        const bool stopped = owner.stop(3000);
        const auto ended = owner.snapshot(); DWORD flags = 0;
        check("cooperative stop wakes and joins owned child without force", stopped && ended.cleanupComplete
            && ended.exitCodeValid && ended.exitCode == 0 && !ended.forced && !ended.cleanupError);
        check("owner event and mapping release only after child exit", stopped && !owner.channel() && !owner.inputReadyEvent()
            && !GetHandleInformation(borrowed, &flags) && eventGone(name));
        const bool relaunched = owner.launch(executable, L"", WorkerProcess::Kind::fixtureProbe, 3000);
        const auto newName = owner.mappingName();
        check("next owner launch uses distinct fresh event identity", relaunched && newName != name && owner.inputReadyEvent()
            && await([&] { return owner.poll().phase == WorkerProcess::Phase::ready; }) && eventGone(name));
        // Stop while the child waits at its bounded pre-pop barrier. No input
        // was published in this generation, so releasing that barrier would
        // incorrectly demand an input notification.
        check("fresh idle generation stops and releases its event", owner.stop(3000) && !owner.snapshot().forced
            && !owner.inputReadyEvent() && eventGone(newName));
    }
    size_t failed = 0; for (const auto& r : results) if (!r.passed) ++failed;
    std::ofstream report(std::filesystem::path(argv[1]), std::ios::binary);
    report << "{\"count\":" << results.size() << ",\"failed\":" << failed << ",\"cases\":[";
    for (size_t i = 0; i < results.size(); ++i)
        report << (i ? "," : "") << "{\"name\":\"" << results[i].name << "\",\"passed\":" << (results[i].passed ? "true" : "false") << '}';
    report << "]}";
    std::cout << results.size() << " checks, " << failed << " failed\n";
    return failed || !report ? 1 : 0;
}
