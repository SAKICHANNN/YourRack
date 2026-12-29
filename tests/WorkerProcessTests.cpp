#include "transport/WorkerProcess.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

using namespace aura::transport;
namespace {
struct Result { std::string name; bool passed; };
std::vector<Result> results;
bool allRecovered = true;
double maximumProbeError = 0, maximumGraphError = 0;
DWORD descendantMembershipError = ERROR_SUCCESS, descendantWaitAtStop = WAIT_FAILED;
DWORD descendantWaitLater = WAIT_FAILED, descendantExit = 0;
bool descendantMember = false, descendantExitValid = false, descendantRootClean = false;
WorkerProcess::Snapshot descendantBeforeStop, descendantAfterStop;
struct JobIdentity { DWORD pid = 0, error = 0; bool member = false; std::string image; };
DWORD descendantJobQueryError = ERROR_SUCCESS;
std::vector<JobIdentity> descendantJobIdentities;
constexpr UINT sentStopMessage = WM_APP + 73, postedStopMessage = WM_APP + 74;
constexpr LRESULT sentStopReply = 0x4a11;
struct SentStopObservation {
    std::string mode;
    ULONGLONG elapsed = 0;
    DWORD exactWait = WAIT_FAILED, exactExit = 0;
    bool exactExitValid = false, stopped = false, mappingReleased = false, postedRemained = false;
    bool postedSucceeded = false, windowValid = false, peekResult = false;
    UINT peekMessage = 0;
    unsigned sentCount = 0, nestedAttempts = 0, ordinaryCount = 0;
    bool nestedRejected = true, ownershipUnchanged = true;
    WorkerProcess::Snapshot snapshot;
};
std::vector<SentStopObservation> sentStopObservations;
struct SentStopWindow {
    WorkerProcess& owner;
    HWND window = nullptr;
    std::wstring className;
    DWORD workerPid = 0;
    bool insideStop = false, nestedRejected = true, ownershipUnchanged = true;
    unsigned sentCount = 0, nestedAttempts = 0, ordinaryCount = 0;
    explicit SentStopWindow(WorkerProcess& worker) : owner(worker) {
        className = L"AuraSentStopTest-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        WNDCLASSW type{}; type.lpfnWndProc = procedure; type.hInstance = GetModuleHandleW(nullptr); type.lpszClassName = className.c_str();
        if (RegisterClassW(&type)) window = CreateWindowExW(0, className.c_str(), L"AURA test-only sent-message owner",
            0, 0, 0, 0, 0, nullptr, nullptr, type.hInstance, this);
    }
    ~SentStopWindow() {
        if (window) DestroyWindow(window);
        UnregisterClassW(className.c_str(), GetModuleHandleW(nullptr));
    }
    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM word, LPARAM param) {
        if (message == WM_NCCREATE) {
            const auto* creation = reinterpret_cast<const CREATESTRUCTW*>(param);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
        }
        auto* state = reinterpret_cast<SentStopWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (state && message == sentStopMessage && word == state->workerPid) {
            ++state->sentCount;
            if (state->insideStop) {
                ++state->nestedAttempts;
                const auto before = state->owner.snapshot();
                const auto* channel = state->owner.channel(); const auto name = state->owner.mappingName();
                state->nestedRejected &= !state->owner.stop(0);
                const auto& after = state->owner.snapshot();
                state->ownershipUnchanged &= channel == state->owner.channel() && name == state->owner.mappingName()
                    && before.processId == after.processId && before.phase == after.phase && before.winError == after.winError
                    && before.cleanupError == after.cleanupError && before.forced == after.forced
                    && before.cleanupComplete == after.cleanupComplete && before.exitCodeValid == after.exitCodeValid
                    && before.exitCode == after.exitCode && before.jobSnapshotsComplete == after.jobSnapshotsComplete
                    && before.retainedProcessesExited == after.retainedProcessesExited;
            }
            return sentStopReply;
        }
        if (state && message == postedStopMessage) { ++state->ordinaryCount; return 0; }
        return DefWindowProcW(hwnd, message, word, param);
    }
};
std::string jsonString(const std::string& source) {
    std::string result = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : source) {
        if (c == '\\' || c == '"') { result += '\\'; result += static_cast<char>(c); }
        else if (c < 32) { result += "\\u00"; result += hex[c >> 4]; result += hex[c & 15]; }
        else result += static_cast<char>(c);
    }
    return result + '"';
}
void recordJobIdentities(const WorkerProcess& owner) {
    std::array<DWORD, WorkerProcess::retainedIdentityCapacity> ids{};
    DWORD count = 0;
    descendantJobQueryError = owner.queryJobProcessIds(ids.data(), static_cast<DWORD>(ids.size()), count);
    if (descendantJobQueryError) return;
    for (DWORD i = 0; i < count; ++i) {
        JobIdentity identity; identity.pid = ids[i];
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ids[i]);
        if (!process) identity.error = GetLastError();
        else {
            identity.error = owner.queryJobMembership(process, identity.member);
            if (!identity.error && identity.member) {
                wchar_t path[32768]{}; DWORD length = 32768;
                if (!QueryFullProcessImageNameW(process, 0, path, &length)) identity.error = GetLastError();
                else {
                    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
                    if (!bytes) identity.error = GetLastError();
                    else {
                        identity.image.resize(static_cast<size_t>(bytes));
                        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, static_cast<int>(length), identity.image.data(), bytes, nullptr, nullptr))
                            identity.error = GetLastError();
                    }
                }
            }
            if (!CloseHandle(process) && !identity.error) identity.error = GetLastError();
        }
        descendantJobIdentities.push_back(std::move(identity));
    }
}
void check(std::string name, bool passed) { results.push_back({std::move(name), passed}); }
struct Handle {
    HANDLE value = nullptr;
    explicit Handle(HANDLE handle = nullptr) : value(handle) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
template<class F> bool await(F predicate, DWORD timeout = 3000) {
    const auto before = GetTickCount64();
    do { if (predicate()) return true; Sleep(1); } while (GetTickCount64() - before < timeout);
    return predicate();
}
bool ready(WorkerProcess& owner, DWORD timeout = 5000) {
    return await([&] { const auto s = owner.poll(); return s.phase == WorkerProcess::Phase::ready || s.phase == WorkerProcess::Phase::failed; }, timeout)
        && owner.snapshot().phase == WorkerProcess::Phase::ready;
}
bool failed(WorkerProcess& owner, DWORD timeout = 3000) {
    return await([&] { return owner.poll().phase == WorkerProcess::Phase::failed; }, timeout);
}
bool mappingGone(const std::wstring& name) {
    Handle mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str()));
    return !mapping.value && GetLastError() == ERROR_FILE_NOT_FOUND;
}
HANDLE retain(const WorkerProcess& owner) {
    return OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.snapshot().processId);
}
bool clean(WorkerProcess& owner, HANDLE child, const std::wstring& name, DWORD grace = 1000) {
    const bool stopped = owner.stop(grace);
    const auto& snapshot = owner.snapshot();
    const bool recovered = stopped && snapshot.cleanupComplete && snapshot.cleanupError == 0
        && snapshot.phase == WorkerProcess::Phase::stopped && owner.channel() == nullptr
        && child && WaitForSingleObject(child, 0) == WAIT_OBJECT_0 && mappingGone(name);
    allRecovered &= recovered;
    return recovered;
}
Packet input(uint64_t sequence, uint32_t count = frames) {
    Packet packet; packet.sequence = sequence; packet.count = count;
    for (uint32_t i = 0; i < count; ++i) {
        packet.audio[0][i] = std::sin(float(sequence * 17 + i) * .13f) * .4f;
        packet.audio[1][i] = -packet.audio[0][i];
    }
    return packet;
}
bool gain(WorkerProcess& owner, double& maximum, uint64_t firstSequence = 1) {
    if (!owner.channel()) return false;
    bool ok = true;
    for (uint64_t n = 0; n < 9 && ok; ++n) {
        const auto source = input(firstSequence + n, n % 3 == 0 ? 1u : n % 3 == 1 ? 127u : frames);
        Packet output;
        ok = push(owner.channel()->input, source) && await([&] { return pop(owner.channel()->output, output); });
        ok &= output.sequence == source.sequence && output.count == source.count;
        for (int c = 0; c < 2; ++c) for (uint32_t i = 0; i < source.count; ++i)
            maximum = std::max(maximum, std::abs(double(output.audio[c][i]) - source.audio[c][i] * .5));
    }
    return ok;
}
}

// PROBE FIXTURE APP SESSION OUTPUT. SESSION must be the existing gain=0.5
// graph fixture. All waits, fault injection and file copies are test-only.
int wmain(int argc, wchar_t** argv) {
    if (argc != 6) return 2;
    namespace fs = std::filesystem;
    const auto probe = fs::absolute(argv[1]).wstring();
    const auto fixture = fs::absolute(argv[2]);
    const auto app = fs::absolute(argv[3]).wstring();
    const auto session = fs::absolute(argv[4]).wstring();
    const auto report = fs::absolute(argv[5]);
    const auto directory = report.parent_path() / (L"worker lifecycle " + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(directory)) return 3;
    const auto staged = [&](const wchar_t* mode) {
        const auto path = directory / (L"AuraWorkerLifecycle-" + std::wstring(mode) + L".exe");
        fs::copy_file(fixture, path, fs::copy_options::none);
        return path.wstring();
    };
    const auto fixtureReady = staged(L"ready1"), startupHang = staged(L"startuphang"), initError = staged(L"ready2");
    const auto errorFull = staged(L"errorfull"), badReady = staged(L"ready3"), badHeader = staged(L"badheader");
    const auto tooMuchLatency = staged(L"latency"), exit259 = staged(L"exit259"), processingHang = staged(L"processinghang");
    const auto inheritance = staged(L"inherit"), descendants = staged(L"descendant");
    const auto stopError = staged(L"stoperror");
    const auto badDeclared = staged(L"baddeclared"), badPrepared = staged(L"badprepared"), badProtocol = staged(L"badprotocol");
    const auto mutateDeclared = staged(L"mutatedeclared"), mutatePrepared = staged(L"mutateprepared");
    const auto stopDeclared = staged(L"stopdeclared"), stopPrepared = staged(L"stopprepared");
    {
        Shared header;
        check("audio ABI6 defaults declare 48k and require an unprepared worker ack", version == 6 && header.protocol == 6
            && header.sampleRate == 48000 && header.preparedSampleRate == 0 && supportedSampleRate(44100)
            && supportedSampleRate(48000) && supportedSampleRate(96000) && !supportedSampleRate(0)
            && supportedSampleRate(88200) && supportedSampleRate(176400) && supportedSampleRate(192000)
            && !supportedSampleRate(32000) && !supportedSampleRate(88201) && !supportedSampleRate(UINT32_MAX));
        check("audio ABI6 requires unprepared history with zero known coverage", unpreparedDeclaration(header));
        const auto sameSizeOldName = WorkerProcess::uniqueLocalName(L"AuraV4AbiReject");
        {
            Mapping server, reader; const bool created = server.open(sameSizeOldName, true);
            if (server.data) server.data->protocol = 4;
            check("ABI5 rejects same byte size version4 header", created && !reader.open(sameSizeOldName, false));
        }
        const bool sameSizeRecovered = mappingGone(sameSizeOldName); allRecovered &= sameSizeRecovered;
        check("same size version4 mapped views reclaimed", sameSizeRecovered);
        const auto name = WorkerProcess::uniqueLocalName(L"AuraOldAbiReject");
        {
            Mapping server, reader; const bool created = server.open(name, true);
            check("setup old-protocol mapping rejection", created && server.data);
            if (server.data) server.data->protocol = 3;
            check("new mapping reader rejects advertised ABI3 before use", created && !reader.open(name, false));
        }
        const bool reclaimed = mappingGone(name); allRecovered &= reclaimed;
        check("old-protocol rejection mapped views reclaimed", reclaimed);
    }
    WorkerProcess owner;
    check("relative executable rejected before creating any child", !owner.launch(L"relative.exe", L"", WorkerProcess::Kind::fixtureProbe)
        && owner.channel() == nullptr && owner.snapshot().processId == 0 && owner.snapshot().cleanupComplete);
    check("zero startup deadline rejected", !owner.launch(probe, L"", WorkerProcess::Kind::fixtureProbe, 0));
    check("invalid worker kind rejected", !owner.launch(probe, L"", static_cast<WorkerProcess::Kind>(99)));
    check("missing graph session rejected before child creation", !owner.launch(app, (directory / L"missing.aura").wstring()) && owner.snapshot().processId == 0);
    for (const uint32_t rate : {0u, 32000u, 88201u, UINT32_MAX}) {
        check("unsupported sample rate rejected before mapping or child creation", !owner.launch(probe, L"", WorkerProcess::Kind::fixtureProbe, 5000, {}, rate)
            && owner.channel() == nullptr && owner.mappingName().empty() && owner.snapshot().processId == 0 && owner.snapshot().sampleRate == 0
            && owner.snapshot().cleanupComplete && owner.snapshot().winError == ERROR_INVALID_PARAMETER);
    }
    check("real probe launch", owner.launch(probe, L"", WorkerProcess::Kind::fixtureProbe, 5000));
    {
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("real probe readiness and Local UUID mapping", ready(owner) && name.rfind(L"Local\\AuraDsp-", 0) == 0
            && name.find(L'{') != std::wstring::npos && owner.channel()->ownerPid == GetCurrentProcessId()
            && owner.channel()->sampleRate == 48000 && owner.channel()->preparedSampleRate == 48000 && owner.snapshot().sampleRate == 48000);
        const auto previous = owner.snapshot(); auto* channel = owner.channel();
        check("duplicate launch leaves original owner and channel intact", !owner.launch(fixtureReady, L"", WorkerProcess::Kind::fixtureProbe, 10000, {}, 96000)
            && owner.channel() == channel && owner.mappingName() == name && owner.snapshot().processId == previous.processId
            && owner.snapshot().phase == previous.phase && owner.snapshot().winError == previous.winError && owner.snapshot().sampleRate == 48000
            && channel->sampleRate == 48000 && channel->preparedSampleRate == 48000);
        check("real probe applies gain across child mapping", gain(owner, maximumProbeError) && maximumProbeError == 0);
        Packet crash = input(10); crash.flags = 2;
        check("real probe crash86 submitted", owner.channel() && push(owner.channel()->input, crash));
        check("real retained process HANDLE observes crash86", await([&] { return owner.poll().exitCodeValid; })
            && owner.snapshot().phase == WorkerProcess::Phase::failed && owner.snapshot().exitCode == 86);
        check("crash cleanup reclaims owned child and mapping", clean(owner, child.value, name) && !owner.snapshot().forced);
        check("crash diagnosis survives stop", owner.snapshot().winError == ERROR_BROKEN_PIPE && owner.snapshot().exitCode == 86);
        const auto oldName = name;
        check("restart launches fresh owner epoch", owner.launch(probe, L"", WorkerProcess::Kind::fixtureProbe, 5000));
        Handle next(retain(owner)); const auto newName = owner.mappingName();
        check("restart uses fresh UUID and zeroed queues", ready(owner) && newName != oldName && mappingGone(oldName)
            && acquire(owner.channel()->input.write) == 0 && acquire(owner.channel()->output.write) == 0);
        double error = 0;
        check("restart accepts fresh sequence one without stale output", gain(owner, error) && error == 0);
        check("cooperative probe stop is complete and not forced", clean(owner, next.value, newName) && !owner.snapshot().forced && owner.snapshot().exitCode == 0);
        check("stop is idempotent and retains cleanup facts", owner.stop() && owner.snapshot().cleanupComplete && !owner.snapshot().forced);
    }
    for (const uint32_t rate : {44100u, 96000u}) {
        check("real probe launches at selected supported rate", owner.launch(probe, L"", WorkerProcess::Kind::fixtureProbe, 5000, {}, rate));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("real probe acknowledges copied selected rate before ready1", ready(owner) && owner.snapshot().sampleRate == rate
            && owner.channel()->sampleRate == rate && owner.channel()->preparedSampleRate == rate && owner.channel()->protocol == version);
        double error = 0;
        check("selected-rate real probe preserves sequence and synthetic gain", gain(owner, error) && error == 0);
        check("selected-rate probe stop preserves acknowledgement and reclaims epoch", clean(owner, child.value, name)
            && owner.snapshot().sampleRate == rate && !owner.snapshot().winError && !owner.snapshot().forced && owner.snapshot().exitCode == 0);
    }
    for (const auto& item : std::vector<std::pair<std::wstring, DWORD>>{
        {badReady, ERROR_INVALID_DATA}, {badHeader, ERROR_INVALID_DATA}, {tooMuchLatency, ERROR_INVALID_DATA},
        {badDeclared, ERROR_INVALID_DATA}, {badPrepared, ERROR_INVALID_DATA}, {badProtocol, ERROR_INVALID_DATA},
        {staged(L"badkind"), ERROR_INVALID_DATA}, {staged(L"unpreparedhistory"), ERROR_INVALID_DATA},
        {staged(L"finitehistory"), ERROR_INVALID_DATA}, {staged(L"unknownhistory"), ERROR_INVALID_DATA},
        {staged(L"belowcoverage"), ERROR_INVALID_DATA}, {staged(L"overcoverage"), ERROR_INVALID_DATA}}) {
        check("malformed startup worker launch", owner.launch(item.first, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("malformed ready header latency or rate fails explicitly", failed(owner) && owner.snapshot().winError == item.second && !owner.snapshot().sampleRate);
        check("malformed startup resources are reclaimed", clean(owner, child.value, name));
    }
    for (const auto& executable : {mutateDeclared, mutatePrepared}) {
        check("post-ready sample-rate mutation fixture launches", owner.launch(executable, L"", WorkerProcess::Kind::fixtureProbe, 2000, {}, 44100));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("sample-rate mutation fixture starts with exact prepared acknowledgement", ready(owner) && owner.snapshot().sampleRate == 44100
            && owner.channel()->sampleRate == 44100 && owner.channel()->preparedSampleRate == 44100);
        Packet response;
        const bool mutated = owner.channel() && push(owner.channel()->input, input(1)) && await([&] { return pop(owner.channel()->output, response); });
        check("fixture publishes actual rate metadata mutation after ready", mutated && response.sequence == 1
            && (executable == mutateDeclared ? owner.channel()->sampleRate == 96000 : owner.channel()->preparedSampleRate == 96000));
        check("owner rejects immutable declared or prepared rate mutation", failed(owner) && owner.snapshot().winError == ERROR_INVALID_DATA
            && owner.snapshot().sampleRate == 44100);
        if (owner.channel()) { owner.channel()->sampleRate = 44100; owner.channel()->preparedSampleRate = 44100; }
        owner.poll();
        check("restored rate metadata cannot erase first protocol failure", owner.snapshot().phase == WorkerProcess::Phase::failed
            && owner.snapshot().winError == ERROR_INVALID_DATA && owner.snapshot().sampleRate == 44100);
        check("post-ready rate mutation failure is reclaimed and preserved", clean(owner, child.value, name)
            && owner.snapshot().winError == ERROR_INVALID_DATA && owner.snapshot().sampleRate == 44100 && !owner.snapshot().forced && owner.snapshot().exitCode == 0);
    }
    for (const auto& executable : {stopDeclared, stopPrepared}) {
        check("sample-rate mutation during stop fixture launches", owner.launch(executable, L"", WorkerProcess::Kind::fixtureProbe, 2000, {}, 96000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("stop mutation begins from valid acknowledged selected rate", ready(owner) && owner.snapshot().sampleRate == 96000);
        check("final stop read retains contradictory rate even after ready0", clean(owner, child.value, name)
            && owner.snapshot().winError == ERROR_INVALID_DATA && owner.snapshot().sampleRate == 96000 && owner.snapshot().exitCodeValid
            && owner.snapshot().exitCode == 0 && !owner.snapshot().forced);
    }
    for (const auto& mode : {L"mutatehistory", L"mutatekind", L"mutatelatency", L"stophistory", L"stopkind", L"stoplatency"}) {
        const bool stopping = std::wstring(mode).starts_with(L"stop");
        check("immutable prepared contract fixture launches", owner.launch(staged(mode), L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("history fixture ready captures complete finite ack", ready(owner) && owner.snapshot().historyKind == HistoryKind::finite
            && owner.snapshot().historySamples == 0 && owner.snapshot().warmupCoverageSamples == 0);
        if (!stopping) {
            Packet response;
            check("actual fixture publishes changed metadata after a real input", owner.channel() && push(owner.channel()->input, input(1))
                && await([&] { return pop(owner.channel()->output, response); }) && response.sequence == 1);
            check("valid but changed complete acknowledgement is rejected", failed(owner) && owner.snapshot().winError == ERROR_INVALID_DATA);
        }
        check("final stop retains immutable history latency kind failure and exact cleanup", clean(owner, child.value, name)
            && owner.snapshot().winError == ERROR_INVALID_DATA && owner.snapshot().historyKind == HistoryKind::finite
            && owner.snapshot().warmupCoverageSamples == 0 && owner.snapshot().latencyFrames == 0
            && !owner.snapshot().forced && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 0);
    }
    {
        check("real graph continuity qualification launches", owner.launch(app, session, WorkerProcess::Kind::graph, 10000));
        Handle child(retain(owner)); const auto name = owner.mappingName(); double error = 0;
        check("first nonzero arbitrary sequence and nine contiguous variable packets accepted", ready(owner) && gain(owner, error, 77) && error <= 1e-6);
        check("submit skipped sequence to actual DSP worker", owner.channel() && push(owner.channel()->input, input(87)));
        check("actual DSP worker exits7 for sequence gap", await([&] { return owner.poll().exitCodeValid; })
            && owner.snapshot().exitCode == 7 && owner.snapshot().phase == WorkerProcess::Phase::failed);
        check("sequence failure has exact cleanup without force", clean(owner, child.value, name) && !owner.snapshot().forced
            && owner.snapshot().exitCode == 7 && owner.snapshot().winError);
    }
    for (const auto& executable : {initError, errorFull}) {
        check("initialization failure fixture launch", owner.launch(executable, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        const bool failure = failed(owner);
        const auto text = owner.snapshot().initializationError;
        check("ready2 initialization error is bounded and published", failure && owner.snapshot().winError == ERROR_DLL_INIT_FAILED
            && text == (executable == initError ? std::string("fixture initialization failure") : std::string(256, 'x')));
        if (owner.channel()) {
            std::memset(owner.channel()->initializationError, 'z', 256);
            InterlockedExchange(&owner.channel()->ready, 3);
        }
        owner.poll();
        check("first initialization text and cause are sticky after protocol changes", owner.snapshot().initializationError == text
            && owner.snapshot().winError == ERROR_DLL_INIT_FAILED && owner.snapshot().phase == WorkerProcess::Phase::failed);
        check("initialization failure stop reclaims resources and preserves text", clean(owner, child.value, name) && owner.snapshot().initializationError == text);
    }
    {
        check("startup hang launches an owned process", owner.launch(startupHang, L"", WorkerProcess::Kind::fixtureProbe, 300));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("startup deadline fails without claiming ready", failed(owner, 1500) && owner.snapshot().winError == ERROR_TIMEOUT);
        if (owner.channel()) {
            owner.channel()->preparedSampleRate = owner.channel()->sampleRate;
            owner.channel()->historyKind = HistoryKind::finite;
            owner.channel()->historySamples = owner.channel()->warmupCoverageSamples = owner.channel()->latencySamples;
            InterlockedExchange(&owner.channel()->ready, 1);
        }
        owner.poll();
        check("late ready cannot undo startup deadline failure", owner.snapshot().phase == WorkerProcess::Phase::failed
            && owner.snapshot().winError == ERROR_TIMEOUT && owner.snapshot().sampleRate == 0
            && owner.snapshot().historyKind == HistoryKind::unprepared);
        const auto before = GetTickCount64();
        check("startup hang is force-stopped within bounded grace", clean(owner, child.value, name, 20)
            && owner.snapshot().forced && owner.snapshot().exitCode == 99 && GetTickCount64() - before < 2500);
    }
    {
        check("exit259 fixture launches", owner.launch(exit259, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("exit259 is terminal by HANDLE and never STILL_ACTIVE readiness", await([&] { return owner.poll().exitCodeValid; })
            && owner.snapshot().phase == WorkerProcess::Phase::failed
            && owner.snapshot().exitCode == 259 && WaitForSingleObject(child.value, 0) == WAIT_OBJECT_0);
        check("exit259 owned resources are reclaimed", clean(owner, child.value, name) && owner.snapshot().exitCode == 259 && !owner.snapshot().forced);
    }
    {
        check("processing hang fixture launches", owner.launch(processingHang, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("processing hang begins after real ready", ready(owner) && push(owner.channel()->input, input(1))
            && await([&] { return acquire(owner.channel()->active) == 1; }));
        check("processing hang cleanup terminates only owned job", clean(owner, child.value, name, 20) && owner.snapshot().forced && owner.snapshot().exitCode == 99);
    }
    {
        check("ready protocol mutation fixture launches", owner.launch(fixtureReady, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("ready protocol mutation starts ready", ready(owner));
        if (owner.channel()) InterlockedExchange(&owner.channel()->ready, 3);
        check("unknown ready state is rejected even after startup", failed(owner) && owner.snapshot().winError == ERROR_INVALID_DATA);
        check("post-ready protocol failure cleanup", clean(owner, child.value, name));
    }
    {
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        Handle event(CreateEventW(&attributes, TRUE, FALSE, nullptr));
        check("noninheritance fixture launches with an inheritable parent event", event.value && owner.launch(inheritance, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        Packet challenge; challenge.sequence = reinterpret_cast<ULONG_PTR>(event.value); challenge.count = 1;
        Packet response;
        check("owned child cannot signal parent's inheritable HANDLE", ready(owner) && push(owner.channel()->input, challenge)
            && await([&] { return pop(owner.channel()->output, response); }) && response.flags == 0 && WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
        check("noninheritance fixture cleanup", clean(owner, child.value, name));
    }
    {
        check("owned descendant fixture launches", owner.launch(descendants, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        Packet response;
        const bool spawned = ready(owner) && await([&] { return pop(owner.channel()->output, response); });
        Handle descendant(spawned ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(response.sequence)) : nullptr);
        check("fixture really spawned a live owned descendant", spawned && descendant.value && WaitForSingleObject(descendant.value, 0) == WAIT_TIMEOUT);
        descendantMembershipError = owner.queryJobMembership(descendant.value, descendantMember);
        check("descendant belongs to this exact owned job", descendantMembershipError == ERROR_SUCCESS && descendantMember);
        recordJobIdentities(owner); // Names and membership are test-only observations before stop.
        descendantBeforeStop = owner.snapshot();
        descendantRootClean = clean(owner, child.value, name, 20);
        descendantAfterStop = owner.snapshot();
        if (descendant.value) {
            descendantWaitAtStop = WaitForSingleObject(descendant.value, 0);
            // Diagnostic only: the original immediate stop-completion assertion
            // is retained. This later wait cannot turn its failure into a pass.
            descendantWaitLater = WaitForSingleObject(descendant.value, 1000);
            descendantExitValid = GetExitCodeProcess(descendant.value, &descendantExit) != FALSE;
        }
        const bool recovered = descendantRootClean && descendantAfterStop.forced
            && descendantMembershipError == ERROR_SUCCESS && descendantMember && descendantWaitAtStop == WAIT_OBJECT_0;
        allRecovered &= recovered;
        check("stop reclaims the whole job after root cooperative exit", recovered);
        const auto identityEnd = descendantAfterStop.retainedProcessIds.begin() + descendantAfterStop.retainedIdentityCount;
        check("fixture descendant has an exact retained process HANDLE barrier", spawned
            && std::find(descendantAfterStop.retainedProcessIds.begin(), identityEnd, static_cast<DWORD>(response.sequence)) != identityEnd
            && descendantAfterStop.jobSnapshotsComplete && descendantAfterStop.retainedProcessesExited);
        std::cout << "DESCENDANT membershipError=" << descendantMembershipError << " member=" << descendantMember
                  << " rootClean=" << descendantRootClean << " forced=" << descendantAfterStop.forced
                  << " cleanupComplete=" << descendantAfterStop.cleanupComplete << " cleanupError=" << descendantAfterStop.cleanupError
                  << " retainedDescendants=" << descendantAfterStop.retainedDescendants
                  << " snapshotsComplete=" << descendantAfterStop.jobSnapshotsComplete
                  << " retainedProcessesExited=" << descendantAfterStop.retainedProcessesExited
                  << " rootExit=" << descendantAfterStop.exitCode << " waitAtStop=" << descendantWaitAtStop
                  << " waitLater=" << descendantWaitLater << " exitValid=" << descendantExitValid << " exit=" << descendantExit << '\n';
    }
    {
        check("stop can observe ready2 without a prior poll", owner.launch(initError, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        check("fresh epoch clears previous descendant diagnostics", owner.snapshot().retainedDescendants == 0
            && owner.snapshot().retainedIdentityCount == 0 && !owner.snapshot().retainedIdentitiesTruncated
            && owner.snapshot().jobSnapshotsComplete && !owner.snapshot().retainedProcessesExited);
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("ready2 was really published before direct stop", owner.channel() && await([&] { return acquire(owner.channel()->ready) == 2; }));
        check("stop retains preexisting ready2 cause and text", clean(owner, child.value, name)
            && owner.snapshot().winError == ERROR_DLL_INIT_FAILED && owner.snapshot().initializationError == "fixture initialization failure"
            && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 0);
    }
    {
        check("runtime failure during grace fixture launches", owner.launch(stopError, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("runtime failure during grace begins ready", ready(owner));
        check("stop retains late ready2 nonzero exit and failure text", clean(owner, child.value, name)
            && owner.snapshot().winError == ERROR_PROCESS_ABORTED && owner.snapshot().initializationError == "fixture failure during stop"
            && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 23 && !owner.snapshot().forced);
    }
    {
        check("direct stop terminal259 fixture launches", owner.launch(exit259, L"", WorkerProcess::Kind::fixtureProbe, 2000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("direct stop terminal259 is exited before polling", child.value && WaitForSingleObject(child.value, 3000) == WAIT_OBJECT_0);
        check("stop itself preserves terminal259 as nonzero failure", clean(owner, child.value, name)
            && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 259 && owner.snapshot().winError != 0 && !owner.snapshot().forced);
    }
    {
        check("real graph worker launches from absolute app and session paths", owner.launch(app, session, WorkerProcess::Kind::graph, 10000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("real graph ready handshake has expected zero latency", ready(owner, 12000) && owner.snapshot().latencyFrames == 0
            && owner.snapshot().sampleRate == 48000 && owner.channel()->sampleRate == 48000 && owner.channel()->preparedSampleRate == 48000);
        check("real graph processes gain through production owner mapping", gain(owner, maximumGraphError) && maximumGraphError <= 1e-6);
        check("real graph cooperative stop reclaims child and mapping", clean(owner, child.value, name, 3000) && !owner.snapshot().forced && owner.snapshot().exitCode == 0);
    }
    {
        const auto invalidSession = directory / L"invalid graph session.aura";
        { std::ofstream file(invalidSession); file << "null"; }
        check("real graph invalid session reaches isolated worker", owner.launch(app, invalidSession.wstring(), WorkerProcess::Kind::graph, 10000));
        Handle child(retain(owner)); const auto name = owner.mappingName();
        check("real graph initialization failure publishes diagnostic", failed(owner, 12000)
            && owner.snapshot().winError == ERROR_DLL_INIT_FAILED && !owner.snapshot().initializationError.empty());
        const auto text = owner.snapshot().initializationError;
        check("real graph failure cleanup keeps exit3 and initialization error", clean(owner, child.value, name, 3000)
            && owner.snapshot().exitCodeValid && owner.snapshot().exitCode == 3 && owner.snapshot().initializationError == text && !owner.snapshot().forced);
        check("repeated stop preserves first initialization cause after exit3", owner.stop()
            && owner.snapshot().winError == ERROR_DLL_INIT_FAILED && owner.snapshot().initializationError == text && owner.snapshot().exitCode == 3);
    }
    for (const auto& mode : {L"sentstop", L"senthang"}) {
        WorkerProcess sentOwner;
        SentStopWindow window(sentOwner);
        const bool hangs = std::wstring(mode) == L"senthang";
        const std::string prefix = hangs ? "sent-message stuck child " : "sent-message cooperative child ";
        const bool launched = window.window && sentOwner.launch(staged(mode), L"", WorkerProcess::Kind::fixtureProbe, 2000);
        Handle child(launched ? retain(sentOwner) : nullptr); const auto name = sentOwner.mappingName();
        bool member = false;
        const bool verified = child.value && !sentOwner.queryJobMembership(child.value, member) && member;
        window.workerPid = sentOwner.snapshot().processId;
        Packet challenge{}, response{}; challenge.count = 1;
        challenge.sequence = reinterpret_cast<ULONG_PTR>(window.window);
        const bool prepared = launched && verified && ready(sentOwner) && sentOwner.channel()
            && push(sentOwner.channel()->input, challenge) && await([&] { return pop(sentOwner.channel()->output, response); })
            && response.sequence == challenge.sequence && response.flags == 0;
        check(prefix + "validates an HWND belonging to the exact owner PID", prepared);
        const bool posted = window.window && PostMessageW(window.window, postedStopMessage, 0, 0);
        window.insideStop = true;
        const auto began = GetTickCount64();
        SentStopObservation observation; observation.mode = hangs ? "senthang" : "sentstop";
        observation.stopped = sentOwner.stop(); // Original one-second grace and force barrier.
        observation.elapsed = GetTickCount64() - began;
        window.insideStop = false;
        observation.snapshot = sentOwner.snapshot();
        observation.sentCount = window.sentCount; observation.nestedAttempts = window.nestedAttempts;
        observation.ordinaryCount = window.ordinaryCount; observation.nestedRejected = window.nestedRejected;
        observation.ownershipUnchanged = window.ownershipUnchanged;
        observation.exactWait = child.value ? WaitForSingleObject(child.value, 0) : WAIT_FAILED;
        observation.exactExitValid = child.value && GetExitCodeProcess(child.value, &observation.exactExit);
        observation.mappingReleased = mappingGone(name);
        MSG queued{};
        // Observe/remove our posted message only AFTER stop returned; never
        // DispatchMessage it or enter a general GUI/queued-callback loop.
        observation.postedSucceeded = posted; observation.windowValid = IsWindow(window.window) != FALSE;
        observation.peekResult = PeekMessageW(&queued, window.window, postedStopMessage, postedStopMessage, PM_REMOVE) != FALSE;
        observation.peekMessage = queued.message;
        observation.postedRemained = posted && observation.peekResult && queued.message == postedStopMessage && window.ordinaryCount == 0;
        const auto& snapshot = observation.snapshot;
        const bool recovered = observation.stopped && snapshot.cleanupComplete && !snapshot.cleanupError
            && snapshot.phase == WorkerProcess::Phase::stopped && !sentOwner.channel() && observation.mappingReleased
            && snapshot.jobSnapshotsComplete && snapshot.retainedProcessesExited && observation.exactWait == WAIT_OBJECT_0;
        allRecovered &= recovered;
        check(prefix + "exact owned process HANDLE and mapping are reclaimed", recovered);
        check(prefix + "ordinary posted message remains undispatched", observation.postedRemained && observation.ordinaryCount == 0);
        check(prefix + "nested stop is rejected without changing ownership", observation.nestedAttempts > 0
            && observation.nestedRejected && observation.ownershipUnchanged);
        if (hangs) {
            check(prefix + "services bounded sent traffic without restarting grace", prepared && observation.sentCount > 1);
            check(prefix + "exhausts original grace then forces only the owned job", recovered && snapshot.forced
                && snapshot.exitCodeValid && snapshot.exitCode == 99 && observation.exactExitValid && observation.exactExit == 99
                && observation.elapsed >= 1000 && observation.elapsed < 2000);
        } else {
            check(prefix + "replies synchronously before the original grace expires", prepared && observation.sentCount == 1
                && recovered && !snapshot.forced && !snapshot.winError && snapshot.exitCodeValid && snapshot.exitCode == 0
                && observation.exactExitValid && observation.exactExit == 0 && observation.elapsed < 1000);
        }
        std::cout << "SENT_STOP mode=" << observation.mode << " elapsedMs=" << observation.elapsed
            << " sent=" << observation.sentCount << " nestedAttempts=" << observation.nestedAttempts
            << " nestedRejected=" << observation.nestedRejected << " ownershipUnchanged=" << observation.ownershipUnchanged
            << " postedRemained=" << observation.postedRemained << " forced=" << snapshot.forced
            << " posted=" << observation.postedSucceeded << " windowValid=" << observation.windowValid
            << " peek=" << observation.peekResult << " peekMessage=" << observation.peekMessage
            << " cleanupComplete=" << snapshot.cleanupComplete << " cleanupError=" << snapshot.cleanupError
            << " exactWait=" << observation.exactWait << " exactExit=" << observation.exactExit << '\n';
        sentStopObservations.push_back(std::move(observation));
    }
    // A warmed plain console test process has no background UI/COM threads.
    // Count only our own handles; retained child/event handles are out of scope.
    DWORD beforeHandles = 0, afterHandles = 0;
    const bool measured = GetProcessHandleCount(GetCurrentProcess(), &beforeHandles) != FALSE;
    bool repeated = true;
    for (int i = 0; i < 12; ++i) {
        WorkerProcess repetition;
        const bool started = repetition.launch(fixtureReady, L"", WorkerProcess::Kind::fixtureProbe, 2000);
        Handle child(started ? retain(repetition) : nullptr); const auto name = repetition.mappingName();
        const bool ok = started && ready(repetition) && clean(repetition, child.value, name);
        repeated &= ok;
        if (!ok) repetition.stop(20);
    }
    check("twelve actual child launches stop and release every mapping", repeated);
    check("warmed repeated lifecycle has no process HANDLE growth", measured && GetProcessHandleCount(GetCurrentProcess(), &afterHandles)
        && afterHandles == beforeHandles);
    check("all tested owned processes and mappings reclaimed", allRecovered);
    int failures = 0;
    std::ofstream output(report);
    output << "{\"suite\":\"real WorkerProcess ownership\",\"hardwareOpened\":false,\"audioAbi\":" << version << ",\"count\":" << results.size()
           << ",\"maxProbeError\":" << maximumProbeError << ",\"maxGraphError\":" << maximumGraphError
           << ",\"beforeHandles\":" << beforeHandles << ",\"afterHandles\":" << afterHandles
           << ",\"allRecovered\":" << (allRecovered ? "true" : "false")
           << ",\"descendant\":{\"membershipError\":" << descendantMembershipError << ",\"ownedJobMember\":" << (descendantMember ? "true" : "false")
           << ",\"rootClean\":" << (descendantRootClean ? "true" : "false") << ",\"beforePhase\":" << static_cast<int>(descendantBeforeStop.phase)
           << ",\"afterPhase\":" << static_cast<int>(descendantAfterStop.phase) << ",\"forced\":" << (descendantAfterStop.forced ? "true" : "false")
           << ",\"cleanupComplete\":" << (descendantAfterStop.cleanupComplete ? "true" : "false") << ",\"cleanupError\":" << descendantAfterStop.cleanupError
           << ",\"retainedDescendants\":" << descendantAfterStop.retainedDescendants
           << ",\"jobSnapshotsComplete\":" << (descendantAfterStop.jobSnapshotsComplete ? "true" : "false")
           << ",\"retainedProcessesExited\":" << (descendantAfterStop.retainedProcessesExited ? "true" : "false")
           << ",\"rootWinError\":" << descendantAfterStop.winError << ",\"rootExit\":" << descendantAfterStop.exitCode
           << ",\"waitAtStop\":" << descendantWaitAtStop << ",\"waitLater\":" << descendantWaitLater
           << ",\"exitValid\":" << (descendantExitValid ? "true" : "false") << ",\"exitCode\":" << descendantExit
           << ",\"retainedIdentitiesTruncated\":" << (descendantAfterStop.retainedIdentitiesTruncated ? "true" : "false")
           << ",\"retainedProcessIds\":[";
    for (DWORD i = 0; i < descendantAfterStop.retainedIdentityCount; ++i) {
        if (i) output << ',';
        output << descendantAfterStop.retainedProcessIds[i];
    }
    output << "],\"jobQueryError\":" << descendantJobQueryError << ",\"jobIdentitiesBeforeStop\":[";
    for (size_t i = 0; i < descendantJobIdentities.size(); ++i) {
        const auto& identity = descendantJobIdentities[i];
        if (i) output << ',';
        output << "{\"pid\":" << identity.pid << ",\"error\":" << identity.error
               << ",\"ownedJobMember\":" << (identity.member ? "true" : "false") << ",\"image\":" << jsonString(identity.image) << '}';
    }
    output << "]},\"sentMessageStops\":[";
    for (size_t i = 0; i < sentStopObservations.size(); ++i) {
        const auto& observation = sentStopObservations[i]; const auto& snapshot = observation.snapshot;
        if (i) output << ',';
        output << "{\"mode\":" << jsonString(observation.mode) << ",\"graceMs\":1000,\"forceBarrierMs\":1000,\"elapsedMs\":" << observation.elapsed
            << ",\"sentCount\":" << observation.sentCount << ",\"nestedAttempts\":" << observation.nestedAttempts
            << ",\"nestedRejected\":" << (observation.nestedRejected ? "true" : "false")
            << ",\"ownershipUnchanged\":" << (observation.ownershipUnchanged ? "true" : "false")
            << ",\"ordinaryCount\":" << observation.ordinaryCount << ",\"postedRemained\":" << (observation.postedRemained ? "true" : "false")
            << ",\"postedSucceeded\":" << (observation.postedSucceeded ? "true" : "false")
            << ",\"windowValid\":" << (observation.windowValid ? "true" : "false")
            << ",\"peekResult\":" << (observation.peekResult ? "true" : "false") << ",\"peekMessage\":" << observation.peekMessage
            << ",\"stopped\":" << (observation.stopped ? "true" : "false") << ",\"workerPid\":" << snapshot.processId
            << ",\"phase\":" << static_cast<int>(snapshot.phase) << ",\"forced\":" << (snapshot.forced ? "true" : "false")
            << ",\"winError\":" << snapshot.winError << ",\"cleanupError\":" << snapshot.cleanupError
            << ",\"cleanupComplete\":" << (snapshot.cleanupComplete ? "true" : "false")
            << ",\"jobSnapshotsComplete\":" << (snapshot.jobSnapshotsComplete ? "true" : "false")
            << ",\"retainedProcessesExited\":" << (snapshot.retainedProcessesExited ? "true" : "false")
            << ",\"exitCodeValid\":" << (snapshot.exitCodeValid ? "true" : "false") << ",\"exitCode\":" << snapshot.exitCode
            << ",\"exactWait\":" << observation.exactWait << ",\"exactExitValid\":" << (observation.exactExitValid ? "true" : "false")
            << ",\"exactExit\":" << observation.exactExit << ",\"mappingReleased\":" << (observation.mappingReleased ? "true" : "false") << '}';
    }
    output << "],\"cases\":[";
    for (size_t i = 0; i < results.size(); ++i) {
        failures += !results[i].passed;
        if (i) output << ',';
        output << "{\"name\":\"" << results[i].name << "\",\"passed\":" << (results[i].passed ? "true" : "false") << '}';
        std::cout << (results[i].passed ? "PASS " : "FAIL ") << results[i].name << '\n';
    }
    output << "],\"failed\":" << failures << "}\n";
    return output && !failures ? 0 : 1;
}
