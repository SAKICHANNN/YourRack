#include "transport/SystemRoute.h"
#include "transport/InstalledIngress.h"
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
#include "SystemRouteRenderedCapture.h"
#endif
#include "transport/WasapiStartup.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <iostream>
#include <vector>
#include <thread>

namespace aura
{
struct SystemRouteStatusTests
{
    static WasapiBackend::Diagnostics rejectedCaptureGap()
    {
        WasapiBackend::Diagnostics audio{};
        audio.captureError = audio.renderError = audio.externalFault = E_FAIL;
        audio.inputRate = 48000;
        auto& fault = audio.captureFault;
        fault.stage = WasapiBackend::CaptureFaultStage::continuityRejected; fault.error = E_FAIL;
        fault.rejectReason = transport::CaptureContinuity::RejectReason::gapTooLarge;
        fault.hasPacket = fault.anchored = fault.forwardGapKnown = true;
        fault.expectedPosition = 324480; fault.position = 332879; fault.forwardGapFrames = 8399;
        fault.packetFrames = 480; fault.packetFlags = AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY; fault.inputRate = 48000;
        return audio;
    }
    static bool delayedCaptureCleanup(const juce::File& path, const juce::File& fixture, bool knownGap, bool hangs)
    {
        SystemRoute route; route.started = GetTickCount64();
        route.statusHandle = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (route.statusHandle == INVALID_HANDLE_VALUE || !route.worker.launch(fixture.getFullPathName().toWideCharPointer(), L"",
            transport::WorkerProcess::Kind::fixtureProbe, 3000)) return false;
        const auto deadline = GetTickCount64() + 3000;
        while (route.worker.poll().phase == transport::WorkerProcess::Phase::starting && GetTickCount64() < deadline) Sleep(1);
        if (route.worker.snapshot().phase != transport::WorkerProcess::Phase::ready) return false;
        route.audio = rejectedCaptureGap();
        if (!knownGap) route.audio.captureFault.rejectReason = transport::CaptureContinuity::RejectReason::none;
        route.everRunning = route.backendStopCompleted = true;
        route.latch(E_FAIL, "capture-fault");
        const auto began = GetTickCount64(); route.finish(); const auto elapsed = GetTickCount64() - began;
        const auto result = route.status();
        const bool forced = hangs || !knownGap;
        return route.terminal() && route.exitCode() == 1 && result["reason"].toString() == "capture-fault"
            && int(result["captureFaultForwardGapFrames"].toString().getLargeIntValue()) == 8399
            && int(result["error"]) == E_FAIL && bool(result["backendStopCompleted"])
            && bool(result["workerCleanupComplete"]) && bool(result["workerExitCodeValid"])
            && bool(result["workerJobSnapshotsComplete"]) && bool(result["workerRetainedProcessesExited"])
            && bool(result["workerForced"]) == forced && int(result["workerExitCode"]) == (forced ? 99 : 0)
            && !bool(result["sessionSnapshotRecoverable"])
            && (hangs ? elapsed >= 4500 : !knownGap ? elapsed < 5000 : elapsed >= 1400 && elapsed < 5000);
    }
    static juce::var lateAudioObservation(const WasapiBackend::Diagnostics& next, bool workerFault = false)
    {
        SystemRoute route;
        WasapiBackend::Diagnostics healthy{};
        healthy.capturePhase = healthy.renderPhase = WasapiBackend::Phase::active;
        healthy.clock.status = ClockBridge::Status::running;
        healthy.clock.renderedFrames = healthy.submittedDspFrames = 256;
        route.observeAudioSnapshot(healthy);
        if (workerFault) route.latch(HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED), "worker-fault");
        // The same observation and drain/latch path used by poll's fresh second
        // read. No backend, worker or endpoint exists in this deterministic case.
        route.observeAudioSnapshot(next);
        return route.status();
    }
    static bool continuousLifetime(const juce::File& path, bool explicitStop)
    {
        SystemRoute route;
        // Exercise the actual poll path with a synthetic elapsed year. No backend
        // or worker exists, so this cannot Initialize/Start any physical stream.
        route.started = GetTickCount64() - uint64_t(366) * 86400000;
        route.configuration.runSeconds = 0; route.phase = SystemRoute::Phase::running;
        route.statusHandle = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (route.statusHandle == INVALID_HANDLE_VALUE) return false;
        route.poll();
        if (route.phase != SystemRoute::Phase::running || route.stopRequested || route.normalStop) return false;
        if (explicitStop) route.requestStop();
        else route.configuration.runSeconds = 86400;
        route.poll();
        const auto result = route.status();
        return route.terminal() && route.exitCode() == 0 && route.normalStop && route.errorReason.isEmpty()
            && !bool(result["captureEverStarted"]) && !bool(result["renderEverStarted"]);
    }
    static bool workerFailurePublication()
    {
        SystemRoute route;
        route.process.initializationError = "Cannot create independent worker control channel.";
        const auto status = route.status();
        return bool(status["workerInitializationErrorAvailable"])
            && status["workerInitializationError"].toString() == juce::String::fromUTF8(route.process.initializationError.c_str());
    }
    static bool clockPublication()
    {
        SystemRoute route;
        const auto empty = route.status();
        if (int(empty["clockStatus"]) != int(ClockBridge::Status::unprepared)
            || empty.hasProperty("clockBufferedInputFrames") || empty.hasProperty("clockCorrectionPpm")) return false;
        route.audio.clock.status = ClockBridge::Status::running;
        route.audio.clock.bufferedInputFrames = 2017.25; route.audio.clock.correctionPpm = -17.2;
        const auto running = route.status();
        return int(running["clockStatus"]) == int(ClockBridge::Status::running)
            && double(running["clockBufferedInputFrames"]) == 2017.25 && double(running["clockCorrectionPpm"]) == -17.2;
    }
    static bool inputRepresentationPublication()
    {
        SystemRoute route;
        const auto legacy = route.status();
        if (!legacy["inputPcm24In32"].isBool() || bool(legacy["inputPcm24In32"])) return false;
        route.configuration.audio.exclusiveInput = true;
        route.configuration.audio.inputPcm24In32 = true;
        const auto requested = route.status();
        if (!requested["inputPcm24In32"].isBool() || !bool(requested["inputPcm24In32"])
            || int(requested["inputContainerBits"]) != 0 || int(requested["inputValidBits"]) != 0) return false;
        route.configuration.audio.inputPcm24In32 = false;
        route.audio.inputContainerBits = 32; route.audio.inputValidBits = 24;
        const auto observed = route.status();
        return !bool(observed["inputPcm24In32"]) && int(observed["inputContainerBits"]) == 32
            && int(observed["inputValidBits"]) == 24;
    }
    static bool downmixPublication()
    {
        SystemRoute route;
        route.configuration.audio.stereoDownmix = true;
        const auto requested = route.status();
        if (!bool(requested["stereoDownmix"]) || bool(requested["inputStereoDownmix"])
            || int(requested["inputChannels"]) != 0) return false;
        route.audio.inputChannels = 8; route.audio.inputChannelMask = 0x63f;
        route.audio.inputStereoDownmix = true;
        const auto observed = route.status();
        return bool(observed["inputStereoDownmix"]) && int(observed["inputChannels"]) == 8
            && int(observed["inputChannelMask"]) == 0x63f
            && observed["inputConversion"].toString().contains("LFE omitted")
            && observed["capturePcmScope"].toString().contains("selected channel conversion");
    }
    static bool inputRatePublication()
    {
        SystemRoute route;
        const auto legacy = route.status();
        if (int(legacy["requestedInputSampleRate"]) != 0 || int(legacy["inputRate"]) != 0) return false;
        route.configuration.audio.exclusiveInput = true;
        route.configuration.audio.inputSampleRate = 192000;
        const auto requested = route.status();
        if (int(requested["requestedInputSampleRate"]) != 192000 || int(requested["inputRate"]) != 0) return false;
        route.audio.inputRate = 192000;
        return int(route.status()["inputRate"]) == 192000
            && int(route.status()["requestedInputSampleRate"]) == 192000;
    }
    static juce::var asioInputPublication(const SystemRoute::Configuration& configuration, bool prepared)
    {
        SystemRoute route; route.configuration = configuration;
        if (configuration.entryGated)
        {
            route.entryName = L"native-entry-gate";
            route.process.sampleRate = configuration.audio.outputRate;
            route.audio.capturePhase = route.audio.renderPhase = WasapiBackend::Phase::starting;
            route.audio.renderArmed = !prepared;
            route.phase = SystemRoute::Phase::audioStarting;
        }
        if (prepared)
        {
            route.audio.asioCaptureInput = true;
            route.audio.capturePhase = route.audio.renderPhase = WasapiBackend::Phase::active;
            route.audio.capturePrepared = route.audio.captureStarted = route.audio.renderStarted = true;
            route.audio.inputRate = 48000; route.audio.inputChannels = 2;
            route.audio.inputContainerBits = route.audio.inputValidBits = 32; route.audio.inputIsFloat = true;
            route.audio.asioInputLatencyKnown = true; route.audio.asioInputLatencyFrames = 37;
            route.audio.asioInputPaddingFrames = 128; route.audio.asioAcceptedInputFrames = 768;
            route.audio.submittedDspFrames = 512;
            route.audio.outputClientRate = configuration.audio.outputRate;
            route.audio.actualPeriodFrames = configuration.audio.outputPeriodFrames;
            route.phase = SystemRoute::observedAudioPhase(route.audio);
        }
        return route.status(); // Real publisher; no worker, endpoint or driver exists.
    }
    static bool finalPublicationTimeout(const juce::File& path)
    {
        SystemRoute route; route.started = GetTickCount64();
        route.statusHandle = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (route.statusHandle == INVALID_HANDLE_VALUE || !route.publish()) return false;
        HANDLE reader = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        OVERLAPPED overlap{};
        if (reader == INVALID_HANDLE_VALUE || !LockFileEx(reader, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap))
        { if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader); return false; }
        route.finish(); // A persistent reader cannot turn an unwritten terminal snapshot into success.
        UnlockFileEx(reader, 0, MAXDWORD, MAXDWORD, &overlap); CloseHandle(reader);
        juce::String error; const auto written = SystemRoute::readStatus(path, error);
        return route.terminal() && route.exitCode() == 1 && route.statusError == ERROR_TIMEOUT
            && route.errorReason == "status-write" && error.isEmpty() && written["phase"].toString() == "idle";
    }
    static bool failureDuringStop(const juce::File& statusFile, const juce::File& fixture)
    {
        SystemRoute route;
        route.started = GetTickCount64(); route.configuration.runSeconds = 0;
        route.statusHandle = CreateFileW(statusFile.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (route.statusHandle == INVALID_HANDLE_VALUE || !route.worker.launch(fixture.getFullPathName().toWideCharPointer(), L"",
            transport::WorkerProcess::Kind::fixtureProbe, 3000)) return false;
        const auto deadline = GetTickCount64() + 3000;
        while (route.worker.poll().phase == transport::WorkerProcess::Phase::starting && GetTickCount64() < deadline) Sleep(1);
        if (route.worker.snapshot().phase != transport::WorkerProcess::Phase::ready) return false;
        route.phase = SystemRoute::Phase::workerStarting;
        route.requestStop(); route.poll(); // Actual production finish() owns this stop.
        const auto s = route.status();
        return route.terminal() && route.exitCode() == 1 && s["reason"].toString() == "worker-fault-during-stop"
            && int(s["workerExitCode"]) == 23 && bool(s["workerCleanupComplete"]) && !bool(s["workerForced"])
            && !bool(s["captureEverStarted"]) && !bool(s["renderEverStarted"]);
    }
    static bool readerContention(const juce::File& path)
    {
        SystemRoute route;
        route.started = GetTickCount64();
        route.statusHandle = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (route.statusHandle == INVALID_HANDLE_VALUE || !route.publish()) return false;
        const auto before = route.published;
        HANDLE reader = CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        OVERLAPPED overlap{};
        if (reader == INVALID_HANDLE_VALUE || !LockFileEx(reader, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap))
        { if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader); return false; }
        const bool deferred = route.publish() && route.statusError == 0 && route.errorCode == 0 && route.published == before;
        // Test an actual final-write retry against a legal status reader. The
        // reader releases after 25ms; no audio callback or device is involved.
        std::thread release([&] { Sleep(25); UnlockFileEx(reader, 0, MAXDWORD, MAXDWORD, &overlap); });
        const bool final = route.publish(true);
        release.join(); CloseHandle(reader);
        juce::String error; const auto snapshot = SystemRoute::readStatus(path, error);
        return deferred && final && route.statusError == 0 && error.isEmpty() && int(snapshot["revision"]) == 3;
    }
};
}

namespace
{
juce::var configuration(const juce::File& session)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("schema", 1); o->setProperty("sourceId", "aura-invalid-source-for-offline-test");
    o->setProperty("outputId", "aura-invalid-dac-for-offline-test"); o->setProperty("outputMode", "exclusive");
    o->setProperty("sampleRate", 48000); o->setProperty("periodFrames", 256); o->setProperty("workerQuanta", 3);
    o->setProperty("prefillFrames", 2048); o->setProperty("integerDither", false);
    o->setProperty("session", session.getFullPathName()); o->setProperty("runSeconds", 60);
    return juce::var(o);
}
uint64_t created()
{
    FILETIME c{}, e{}, k{}, u{}; if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    return (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}
juce::var stopStatus(const std::wstring& event)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("schema", "aura-system-route-v1"); o->setProperty("ownerPid", juce::int64(GetCurrentProcessId()));
    o->setProperty("ownerCreated", juce::String(created())); o->setProperty("stopEvent", juce::String(event.c_str()));
    o->setProperty("terminal", false); return juce::var(o);
}
juce::String renderEndpoint()
{
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> e; Microsoft::WRL::ComPtr<IMMDeviceCollection> devices;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e)))
        || FAILED(e->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) return {};
    UINT n = 0; if (FAILED(devices->GetCount(&n)) || !n) return {};
    Microsoft::WRL::ComPtr<IMMDevice> d; LPWSTR id = nullptr;
    if (FAILED(devices->Item(0, &d)) || FAILED(d->GetId(&id))) return {};
    juce::String result(id); CoTaskMemFree(id); return result;
}
}
int wmain(int argc, wchar_t** argv)
{
    if (argc != 3) return 2;
    using aura::SystemRoute; using aura::WasapiBackend;
    struct Result { juce::String name; bool passed; };
    std::vector<Result> results;
    auto check = [&](const char* name, bool passed) { results.push_back({name, passed}); if (!passed) std::cerr << name << " FAILED\n"; };
    const juce::File output(argv[2]);
    const auto directory = output.getParentDirectory().getChildFile("route-cases-" + juce::Uuid().toString());
    check("fresh test directory", directory.createDirectory().wasOk());
    {
        using aura::transport::DiagnosticDirectory;
        const auto legacy = directory.getChildFile("authority"), external = directory.getChildFile(juce::String::fromUTF8("external 记录"));
        check("diagnostic outlet fixtures are ordinary existing directories", legacy.createDirectory().wasOk() && external.createDirectory().wasOk());
        DiagnosticDirectory destination;
        destination.select(legacy, {});
        check("absent diagnostic outlet retains legacy authority without enabling recording", !destination.isExplicit() && !destination.error() && destination.directory() == legacy);
        destination.select(legacy, external.getFullPathName());
        check("explicit diagnostic outlet supports spaces and Unicode", destination.isExplicit() && !destination.error() && destination.directory() == external);
        const auto workingDirectory = juce::File::getCurrentWorkingDirectory();
        const bool cwdChanged = directory.setAsCurrentWorkingDirectory();
        destination.select(legacy, external.getFullPathName());
        const bool selectedWithDriveCwd = !destination.error() && destination.directory() == external;
        const bool cwdRestored = workingDirectory.setAsCurrentWorkingDirectory();
        check("diagnostic outlet uses absolute drive root independently of drive cwd", cwdChanged && selectedWithDriveCwd && cwdRestored);
        const auto record = destination.directory().getChildFile("test-diagnostic.json");
        const HANDLE file = CreateFileW(record.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        const char marker[] = "preserved"; DWORD written = 0;
        const bool wrote = file != INVALID_HANDLE_VALUE && WriteFile(file, marker, sizeof(marker) - 1, &written, nullptr) && written == sizeof(marker) - 1;
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        check("diagnostic data goes only to explicit destination", wrote && !legacy.getChildFile(record.getFileName()).exists());
        const HANDLE collision = CreateFileW(record.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        const auto collisionError = GetLastError();
        if (collision != INVALID_HANDLE_VALUE) CloseHandle(collision);
        check("diagnostic collision preserves original bytes", collision == INVALID_HANDLE_VALUE && collisionError == ERROR_FILE_EXISTS && record.loadFileAsString() == "preserved");
        const auto renamed = external.getSiblingFile("renamed-records");
        const bool moved = MoveFileW(external.getFullPathName().toWideCharPointer(), renamed.getFullPathName().toWideCharPointer()) != FALSE;
        if (moved) MoveFileW(renamed.getFullPathName().toWideCharPointer(), external.getFullPathName().toWideCharPointer());
        check("explicit diagnostic ancestry stays pinned through export", !moved && external.isDirectory() && !renamed.exists());
        const HANDLE writer = CreateFileW(external.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        const auto writerError = GetLastError();
        if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        check("diagnostic pin refuses a competing metadata writer", writer == INVALID_HANDLE_VALUE && writerError == ERROR_SHARING_VIOLATION);
        const juce::StringArray invalid{"relative", "F:", "F:\\", "\\\\server\\share\\records", "\\\\?\\F:\\records",
            directory.getChildFile("missing").getFullPathName(), record.getFullPathName()};
        for (const auto& option : invalid)
        {
            destination.select(legacy, option);
            check("invalid explicit diagnostic outlet never falls back", destination.isExplicit() && destination.error() && destination.directory() == juce::File());
        }
        auto status = juce::JSON::parse(R"({"diagnosticsDirectoryExplicit":true,"diagnosticsDirectoryError":0})");
        status.getDynamicObject()->setProperty("diagnosticsDirectory", external.getFullPathName());
        check("UI discovers external diagnostic record from current status", DiagnosticDirectory::recordDirectory(status, legacy) == external);
        status.getDynamicObject()->setProperty("diagnosticsDirectoryError", 5);
        check("UI refuses explicit failed outlet without legacy fallback", DiagnosticDirectory::recordDirectory(status, legacy) == juce::File());
        check("UI retains old publication compatibility", DiagnosticDirectory::recordDirectory(juce::var(), legacy) == legacy);
    }
    if (juce::String(argv[1]) == "--diagnostics-directory-only")
    {
        juce::Array<juce::var> cases; int failed = 0;
        for (const auto& result : results)
        {
            auto* item = new juce::DynamicObject; item->setProperty("name", result.name); item->setProperty("passed", result.passed);
            cases.add(juce::var(item)); failed += !result.passed;
        }
        auto* summary = new juce::DynamicObject; summary->setProperty("cases", cases); summary->setProperty("failed", failed);
        return output.replaceWithText(juce::JSON::toString(juce::var(summary))) ? (failed ? 1 : 0) : 3;
    }
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
    {
        // No endpoints/driver/worker exist in these preparation-only cases.
        using Capture = aura::test::SystemRouteRenderedCapture;
        DWORD armError = 0;
        check("diagnostic has no ambient arming", !Capture::requested(armError) && !armError);
        SetEnvironmentVariableW(L"AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC", L"wrong-token");
        check("diagnostic rejects wrong explicit token", !Capture::requested(armError) && armError == ERROR_INVALID_PARAMETER);
        SetEnvironmentVariableW(L"AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC", L"arm-48k-512-input45-output01-32s");
        check("diagnostic accepts exact process-local token", Capture::requested(armError) && !armError);
        SetEnvironmentVariableW(L"AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC", nullptr);
        SystemRoute::Configuration config;
        config.audio.outputBackend = WasapiBackend::OutputBackend::asio; config.audio.asioCaptureInput = true;
        config.audio.asioInputLeftChannel = 4; config.audio.asioInputRightChannel = 5;
        config.audio.outputRate = 48000; config.audio.outputPeriodFrames = 512; config.audio.workerQuanta = 12; config.runSeconds = 45;
        check("diagnostic admits exact finite requested tuple before devices", Capture::supported(config));
        config.audio.integerDither = true;
        check("diagnostic rejects dither before devices", !Capture::supported(config)); config.audio.integerDither = false;
        config.runSeconds = 0; check("diagnostic accepts unchanged continuous product configuration with its own bounded monitor", Capture::supported(config));
        config.runSeconds = 630; check("diagnostic refuses unrelated long finite configuration", !Capture::supported(config)); config.runSeconds = 45;
        config.audio.asioInputLeftChannel = 2; check("diagnostic refuses different input pair", !Capture::supported(config)); config.audio.asioInputLeftChannel = 4;
        config.audio.outputRate = 96000; check("diagnostic refuses different nominal rate", !Capture::supported(config)); config.audio.outputRate = 48000;
        Capture trace;
        check("diagnostic cold preparation needs a fresh directory", trace.prepare(config, directory.getChildFile("trace-status.json")) == ERROR_SUCCESS);
        Capture collision;
        check("diagnostic never replaces existing evidence directory", collision.prepare(config, directory.getChildFile("trace-status.json")) == ERROR_ALREADY_EXISTS);
        trace.finish({}); trace.finish({});
        check("diagnostic empty trace stays explicitly incomplete", juce::JSON::parse(directory.getChildFile("native-render-pcm/summary.json"))["status"].toString() == "incomplete");
    }
#endif
    check("route publishes bounded captured worker initialization failure text", aura::SystemRouteStatusTests::workerFailurePublication());
    check("production status omits unprepared clock metrics and publishes signed prepared readings", aura::SystemRouteStatusTests::clockPublication());
    check("input representation request remains separate from prepared format in status", aura::SystemRouteStatusTests::inputRepresentationPublication());
    check("explicit input rate remains a request until actual capture preparation", aura::SystemRouteStatusTests::inputRatePublication());
    check("downmix request and actual source layout publish separately", aura::SystemRouteStatusTests::downmixPublication());
    check("legal status reader defers polling and final publication retries", aura::SystemRouteStatusTests::readerContention(directory.getChildFile("reader-contention.json")));
    check("unwritten final status times out as fault and preserves prior complete JSON", aura::SystemRouteStatusTests::finalPublicationTimeout(directory.getChildFile("reader-timeout.json")));
    const auto stopFailureFixture = directory.getChildFile("AuraWorkerLifecycle-stoperror.exe");
    check("stage stop error fixture", juce::File(argv[1]).copyFileTo(stopFailureFixture));
    check("route retains worker failure published during cooperative stop", aura::SystemRouteStatusTests::failureDuringStop(directory.getChildFile("stop-failure-route.json"), stopFailureFixture));
    const auto slowStopFixture = directory.getChildFile("AuraWorkerLifecycle-slowstop.exe");
    const auto hungStopFixture = directory.getChildFile("AuraWorkerLifecycle-hangstop.exe");
    check("stage delayed shutdown fixture", juce::File(argv[1]).copyFileTo(slowStopFixture));
    check("stage hung shutdown fixture", juce::File(argv[1]).copyFileTo(hungStopFixture));
    check("known rejected capture gap permits healthy delayed child teardown without force",
        aura::SystemRouteStatusTests::delayedCaptureCleanup(directory.getChildFile("capture-slow.json"), slowStopFixture, true, false));
    check("unknown capture cause retains short bounded forced cleanup",
        aura::SystemRouteStatusTests::delayedCaptureCleanup(directory.getChildFile("capture-unknown.json"), slowStopFixture, false, false));
    check("known capture gap never permits a hung child to outlive normal teardown budget",
        aura::SystemRouteStatusTests::delayedCaptureCleanup(directory.getChildFile("capture-hung.json"), hungStopFixture, true, true));
    const auto session = directory.getChildFile("input-session.aura"); session.replaceWithText("{}");
    const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    auto root = configuration(session); SystemRoute::Configuration parsed;
    {
        auto unsupported = root.clone(); unsupported.getDynamicObject()->setProperty("highQualitySrc", true);
        unsupported.getDynamicObject()->setProperty("sampleRate", 176400);
        const auto config = directory.getChildFile("unsupported-precise-output.json");
        config.replaceWithText(juce::JSON::toString(unsupported)); SystemRoute route;
        check("unsupported precise output names SRC rate before querying invalid endpoints", !route.start(config,
            directory.getChildFile("unsupported-precise-output-status.json"), exe)
            && route.status()["reason"].toString() == "high-quality-output-rate"
            && int(route.status()["error"]) == AUDCLNT_E_UNSUPPORTED_FORMAT && int(route.status()["workerPid"]) == 0
            && !bool(route.status()["captureEverStarted"]) && !bool(route.status()["renderEverStarted"]));
    }
    check("strict supported explicit configuration", SystemRoute::parseConfiguration(root, parsed).isEmpty()
        && parsed.audio.loopback && parsed.audio.loopbackKeepAlive && parsed.audio.exclusiveOutput);
    check("array configuration root rejects without changing the accepted request",
        SystemRoute::parseConfiguration(juce::JSON::parse("[]"), parsed).isNotEmpty()
        && parsed.audio.outputBackend == WasapiBackend::OutputBackend::wasapi
        && parsed.audio.loopback && parsed.audio.loopbackKeepAlive && parsed.audio.exclusiveOutput
        && parsed.audio.outputRate == 48000 && parsed.audio.outputPeriodFrames == 256
        && parsed.session == session && parsed.runSeconds == 60 && !parsed.audio.asioRecoveryGuard.enabled);
    check("missing output format preserves legacy Auto", parsed.audio.outputFormat == aura::OutputSampleFormat::automatic);
    for (auto requested : {aura::OutputSampleFormat::automatic, aura::OutputSampleFormat::float32,
        aura::OutputSampleFormat::pcm32, aura::OutputSampleFormat::pcm24In32, aura::OutputSampleFormat::pcm24,
        aura::OutputSampleFormat::pcm20In32, aura::OutputSampleFormat::pcm20, aura::OutputSampleFormat::pcm16})
    {
        auto explicitFormat = root.clone();
        explicitFormat.getDynamicObject()->setProperty("outputFormat", aura::outputSampleFormatToken(requested));
        check("recognized exact output format parsed", SystemRoute::parseConfiguration(explicitFormat, parsed).isEmpty()
            && parsed.audio.outputFormat == requested);
    }
    for (const juce::var& invalid : {juce::var(""), juce::var("AUTO"), juce::var("24"), juce::var("pcm24 "),
        juce::var("pcm24-in-32"), juce::var(24), juce::var(true), juce::var()})
    {
        auto badFormat = root.clone(); badFormat.getDynamicObject()->setProperty("outputFormat", invalid);
        check("invalid output format type or spelling rejects without changing parsed result",
            SystemRoute::parseConfiguration(badFormat, parsed).isNotEmpty() && parsed.audio.outputFormat == aura::OutputSampleFormat::pcm16);
    }
    check("legacy configuration clears prior explicit output request", SystemRoute::parseConfiguration(root, parsed).isEmpty()
        && parsed.audio.outputFormat == aura::OutputSampleFormat::automatic);
    check("experimental clock absent is off", !parsed.audio.experimentalClockRate);
    check("legacy high quality SRC is off", !parsed.audio.highQualitySrc);
    {
        auto asio = root.clone(); auto* fields = asio.getDynamicObject();
        fields->setProperty("outputBackend", "asio"); fields->setProperty("outputId", "");
        fields->setProperty("outputMode", "shared"); fields->setProperty("sourceMode", "capture");
        fields->setProperty("asioDriverId", "{5AF0A297-63D3-43D5-BCAD-838C1494D3B7}");
        fields->setProperty("asioLeftChannel", 0); fields->setProperty("asioRightChannel", 1);
        check("ASIO identity is distinct from MM output and does not require a device open",
            SystemRoute::parseConfiguration(asio, parsed).isEmpty()
            && parsed.audio.outputBackend == aura::WasapiBackend::OutputBackend::asio
            && parsed.audio.renderId.empty() && parsed.audio.asioLeftChannel == 0 && parsed.audio.asioRightChannel == 1
            && !parsed.entryGated && !parsed.audio.exclusiveOutput && !parsed.audio.loopback);
        auto rejectAsio = [&](const char* key, const juce::var& value)
        {
            auto bad = asio.clone(); bad.getDynamicObject()->setProperty(key, value);
            return SystemRoute::parseConfiguration(bad, parsed).isNotEmpty()
                && parsed.audio.outputBackend == aura::WasapiBackend::OutputBackend::asio;
        };
        check("ASIO cannot arm Windows default entry gate", rejectAsio("entryGate", true));
        auto manualLoopback = asio.clone(); manualLoopback.getDynamicObject()->setProperty("sourceMode", "loopback");
        check("explicit manual ASIO loopback retains shared source keepalive without a lease", SystemRoute::parseConfiguration(manualLoopback, parsed).isEmpty()
            && parsed.audio.loopback && parsed.audio.loopbackKeepAlive && !parsed.entryGated && parsed.asioSystemEntry.isVoid());
        check("ASIO cannot treat driver class ID as MM endpoint", rejectAsio("outputId", "physical-output"));
        check("ASIO cannot silently duplicate stereo channels", rejectAsio("asioRightChannel", 0));
        check("ASIO cannot reinterpret WASAPI bit alignment", rejectAsio("outputFormat", "pcm24-in32"));
        check("ASIO cannot use unqualified clock controller", rejectAsio("experimentalClockRate", true));
        check("ASIO driver class must be a GUID", rejectAsio("asioDriverId", "not-a-driver-guid"));
        auto entry = asio.clone(); auto* pairing = new juce::DynamicObject;
        pairing->setProperty("captureId", asio["sourceId"]); pairing->setProperty("targetRenderId", "virtual-playback");
        pairing->setProperty("fallbackRenderId", "windows-reference");
        for (const auto* key : {"asioDriverId", "asioLeftChannel", "asioRightChannel", "sampleRate", "periodFrames"}) pairing->setProperty(key, asio[key]);
        entry.getDynamicObject()->setProperty("asioSystemEntry", juce::var(pairing)); entry.getDynamicObject()->setProperty("entryGate", true);
        check("explicit typed ASIO system pairing parses without native initialization", SystemRoute::parseConfiguration(entry, parsed).isEmpty()
            && parsed.entryGated && parsed.audio.entryGate == nullptr && parsed.audio.renderId.empty()
            && parsed.audio.systemTargetRenderId == L"virtual-playback" && parsed.audio.systemFallbackRenderId == L"windows-reference");
        const auto rejectedEntry = [&](const char* key, const juce::var& value)
        { auto bad = entry.clone(); bad["asioSystemEntry"].getDynamicObject()->setProperty(key, value); return SystemRoute::parseConfiguration(bad, parsed).isNotEmpty(); };
        check("ASIO pairing cannot substitute a driver class for a Windows endpoint", rejectedEntry("fallbackRenderId", asio["asioDriverId"]));
        check("ASIO pairing cannot substitute source channel clock or period", rejectedEntry("captureId", "other-capture")
            && rejectedEntry("asioRightChannel", 4) && rejectedEntry("sampleRate", 96000) && rejectedEntry("periodFrames", 17));
        check("ASIO pairing requires two distinct MM render endpoints", rejectedEntry("fallbackRenderId", "virtual-playback"));
        auto missingGrant = entry.clone(); missingGrant.getDynamicObject()->setProperty("entryGate", false);
        check("paired ASIO cannot bypass staged permission", SystemRoute::parseConfiguration(missingGrant, parsed).isNotEmpty());
        const auto capturePair = entry["asioSystemEntry"];
        const auto arrayBinding = juce::JSON::parse("[]");
        auto arrayEntry = entry.clone(); arrayEntry.getDynamicObject()->setProperty("asioSystemEntry", arrayBinding);
        check("array ASIO system entry has no inferred capture mode and preserves the accepted pairing",
            aura::asioSystemEntrySourceMode(arrayBinding).isEmpty() && !aura::validAsioSystemEntry(arrayBinding)
            && SystemRoute::parseConfiguration(arrayEntry, parsed).isNotEmpty()
            && parsed.audio.outputBackend == WasapiBackend::OutputBackend::asio && parsed.entryGated
            && parsed.audio.systemTargetRenderId == L"virtual-playback" && parsed.audio.systemFallbackRenderId == L"windows-reference"
            && parsed.audio.asioLeftChannel == 0 && parsed.audio.asioRightChannel == 1
            && parsed.audio.outputRate == 48000 && parsed.audio.outputPeriodFrames == 256
            && parsed.session == session && parsed.runSeconds == 60 && aura::sameAsioSystemEntry(parsed.asioSystemEntry, capturePair));
        check("legacy ASIO capture binding stays eight fields with absent source mode", capturePair.getDynamicObject()->getProperties().size() == 8
            && !capturePair.hasProperty("sourceMode") && aura::asioSystemEntrySourceMode(capturePair) == "capture");
        check("legacy capture lease mode remains capture and malformed bindings grant no lease mode",
            aura::asioSystemEntryLeaseMode(capturePair) == "capture" && aura::asioSystemEntryLeaseMode(juce::var{}).isEmpty()
            && aura::asioSystemEntryLeaseMode(juce::var(new juce::DynamicObject())).isEmpty());
        auto explicitCapture = capturePair.clone(); explicitCapture.getDynamicObject()->setProperty("sourceMode", "capture");
        check("explicit capture mode has the same normalized legacy identity", aura::validAsioSystemEntry(explicitCapture) && aura::sameAsioSystemEntry(explicitCapture, capturePair));
        for (const auto& mode : {juce::var{}, juce::var(""), juce::var(false), juce::var(1), juce::var("unknown")})
        {
            auto malformed = capturePair.clone(); malformed.getDynamicObject()->setProperty("sourceMode", mode);
            check("malformed ASIO binding mode never defaults to capture", !aura::validAsioSystemEntry(malformed) && !aura::sameAsioSystemEntry(malformed, capturePair));
        }
        auto loopEntry = entry.clone(); loopEntry.getDynamicObject()->setProperty("sourceMode", "loopback");
        loopEntry.getDynamicObject()->setProperty("sourceId", capturePair["targetRenderId"]);
        auto* loopPair = loopEntry["asioSystemEntry"].getDynamicObject();
        loopPair->setProperty("captureId", capturePair["targetRenderId"]); loopPair->setProperty("sourceMode", "loopback");
        check("typed ASIO render source uses the same exact target and gated startup", SystemRoute::parseConfiguration(loopEntry, parsed).isEmpty()
            && parsed.audio.loopback && parsed.audio.loopbackKeepAlive && parsed.entryGated && parsed.audio.renderId.empty()
            && parsed.audio.captureId == parsed.audio.systemTargetRenderId && parsed.audio.captureId != parsed.audio.systemFallbackRenderId);
        auto changedMode = loopEntry.clone(); changedMode.getDynamicObject()->setProperty("sourceMode", "capture");
        check("ASIO route source mode cannot substitute for explicit binding mode", SystemRoute::parseConfiguration(changedMode, parsed).isNotEmpty());
        auto changedSource = loopEntry.clone(); changedSource["asioSystemEntry"].getDynamicObject()->setProperty("captureId", "other-render");
        check("ASIO loopback cannot pair a different render source and target", SystemRoute::parseConfiguration(changedSource, parsed).isNotEmpty());
        auto changedFallback = loopEntry.clone(); changedFallback["asioSystemEntry"].getDynamicObject()->setProperty("fallbackRenderId", capturePair["targetRenderId"]);
        check("ASIO loopback reference must differ from the source target", SystemRoute::parseConfiguration(changedFallback, parsed).isNotEmpty());
        auto exclusiveLoop = loopEntry.clone(); exclusiveLoop.getDynamicObject()->setProperty("exclusiveInput", true);
        check("ASIO loopback cannot request exclusive input", SystemRoute::parseConfiguration(exclusiveLoop, parsed).isNotEmpty());
        {
            const auto guard=juce::JSON::parse(R"({"minFrames":64,"maxFrames":2048,"preferredFrames":512,"granularity":-1,"nativeType":27})");
            auto guarded=asio.clone();guarded.getDynamicObject()->setProperty("asioRecoveryGuard",guard);
            SystemRoute::Configuration recoveryParsed;
            check("manual ASIO recovery guard parses exact geometry and raw native format without opening a driver",
                SystemRoute::parseConfiguration(guarded,recoveryParsed).isEmpty()
                &&recoveryParsed.audio.asioRecoveryGuard.enabled&&recoveryParsed.audio.asioRecoveryGuard.valid()
                &&recoveryParsed.audio.asioRecoveryGuard.minFrames==64&&recoveryParsed.audio.asioRecoveryGuard.maxFrames==2048
                &&recoveryParsed.audio.asioRecoveryGuard.preferredFrames==512&&recoveryParsed.audio.asioRecoveryGuard.granularity==-1
                &&recoveryParsed.audio.asioRecoveryGuard.nativeType==27&&!recoveryParsed.entryGated&&recoveryParsed.asioSystemEntry.isVoid());
            const auto rejectsGuarded = [&](const juce::var& request)
            {
                // Preserve an already accepted request across every rejected parse.
                const auto& retained=recoveryParsed.audio;
                return SystemRoute::parseConfiguration(request,recoveryParsed).isNotEmpty()
                    &&retained.outputBackend==WasapiBackend::OutputBackend::asio
                    &&retained.asioDriverId==L"{5AF0A297-63D3-43D5-BCAD-838C1494D3B7}"
                    &&retained.asioLeftChannel==0&&retained.asioRightChannel==1&&retained.renderId.empty()
                    &&retained.captureId==asio["sourceId"].toString().toWideCharPointer()
                    &&retained.outputRate==48000&&retained.outputPeriodFrames==256
                    &&retained.asioRecoveryGuard.enabled&&retained.asioRecoveryGuard.minFrames==64
                    &&retained.asioRecoveryGuard.maxFrames==2048&&retained.asioRecoveryGuard.preferredFrames==512
                    &&retained.asioRecoveryGuard.granularity==-1&&retained.asioRecoveryGuard.nativeType==27
                    &&!recoveryParsed.entryGated&&recoveryParsed.asioSystemEntry.isVoid()
                    &&recoveryParsed.session==session&&recoveryParsed.runSeconds==60;
            };
            for(const auto* key : {"minFrames","maxFrames","preferredFrames","granularity","nativeType"})
            {
                auto missing=guarded.clone();missing["asioRecoveryGuard"].getDynamicObject()->removeProperty(key);
                check("ASIO recovery guard rejects each missing field and preserves accepted request",rejectsGuarded(missing));
                for(const juce::var& value : {juce::var(1.0),juce::var("1"),juce::var(true),juce::var(),
                    juce::var(juce::int64(2147483648LL)),juce::var(juce::int64(4294967296LL))})
                {
                    auto invalid=guarded.clone();invalid["asioRecoveryGuard"].getDynamicObject()->setProperty(key,value);
                    check("ASIO recovery guard rejects floating text bool null and integer overflow without changing parsed request",rejectsGuarded(invalid));
                }
                auto negative=guarded.clone();negative["asioRecoveryGuard"].getDynamicObject()->setProperty(key,-2);
                check("ASIO recovery guard rejects out-of-range negative fields without changing parsed request",rejectsGuarded(negative));
            }
            auto unknown=guarded.clone();unknown["asioRecoveryGuard"].getDynamicObject()->setProperty("enabled",true);
            check("ASIO recovery guard rejects extra fields rather than accepting a wider schema",rejectsGuarded(unknown));
            unknown["asioRecoveryGuard"].getDynamicObject()->removeProperty("granularity");
            check("ASIO recovery guard rejects an unknown replacement even at the exact field count",rejectsGuarded(unknown));
            for(const juce::var& value : {juce::var(),juce::var(false),juce::var(1),juce::var("guard"),juce::var(juce::Array<juce::var>{})})
            {
                auto invalid=guarded.clone();invalid.getDynamicObject()->setProperty("asioRecoveryGuard",value);
                check("ASIO recovery guard must be an object and preserves accepted request on rejection",rejectsGuarded(invalid));
            }
            const auto badField = [&](const char* key,int value)
            {
                auto invalid=guarded.clone();invalid["asioRecoveryGuard"].getDynamicObject()->setProperty(key,value);
                return rejectsGuarded(invalid);
            };
            check("ASIO recovery guard rejects zero or reversed geometry",badField("minFrames",0)&&badField("maxFrames",32));
            check("ASIO recovery guard rejects preferred size outside buffer range",badField("preferredFrames",32)&&badField("preferredFrames",4096));
            check("ASIO recovery guard rejects invalid native reserved and DSD codes",badField("nativeType",-1)&&badField("nativeType",5)&&badField("nativeType",32));
            auto gated=guarded.clone();gated.getDynamicObject()->setProperty("entryGate",true);
            check("ASIO recovery guard cannot grant staged system entry",rejectsGuarded(gated));
            gated.getDynamicObject()->setProperty("entryGate","false");
            check("ASIO recovery guard cannot coerce textual gate to manual mode",rejectsGuarded(gated));
            for(const auto& systemRoute : {entry,loopEntry})
            {
                auto invalid=systemRoute.clone();invalid.getDynamicObject()->setProperty("asioRecoveryGuard",guard.clone());
                check("ASIO recovery guard rejects both capture and loopback system pairings",rejectsGuarded(invalid));
                invalid.getDynamicObject()->setProperty("entryGate",false);
                check("ASIO recovery guard rejects system binding even with an unarmed entry gate",rejectsGuarded(invalid));
            }
            auto wasapi=root.clone();wasapi.getDynamicObject()->setProperty("asioRecoveryGuard",guard.clone());
            check("WASAPI cannot carry an ASIO recovery guard",rejectsGuarded(wasapi));
            wasapi.getDynamicObject()->setProperty("outputBackend","wasapi");
            check("explicit WASAPI backend cannot carry an ASIO recovery guard",rejectsGuarded(wasapi));
            auto manualFalse=guarded.clone();manualFalse.getDynamicObject()->setProperty("entryGate",false);
            check("manual ASIO recovery guard accepts an explicitly false gate",
                SystemRoute::parseConfiguration(manualFalse,recoveryParsed).isEmpty()
                &&recoveryParsed.audio.asioRecoveryGuard.enabled&&!recoveryParsed.entryGated);
            auto manualRecoveryLoop=manualLoopback.clone();manualRecoveryLoop.getDynamicObject()->setProperty("asioRecoveryGuard",guard.clone());
            check("manual ASIO loopback recovery remains ungated without Windows system pairing",
                SystemRoute::parseConfiguration(manualRecoveryLoop,recoveryParsed).isEmpty()
                &&recoveryParsed.audio.loopback&&recoveryParsed.audio.asioRecoveryGuard.enabled&&!recoveryParsed.entryGated);
            auto nativeZero=guarded.clone();nativeZero["asioRecoveryGuard"].getDynamicObject()->setProperty("nativeType",0);
            check("ASIO recovery guard accepts supported native zero code without treating it as absent",
                SystemRoute::parseConfiguration(nativeZero,recoveryParsed).isEmpty()&&recoveryParsed.audio.asioRecoveryGuard.nativeType==0);
            check("legacy manual ASIO without guard clears a previously guarded recovery request",
                SystemRoute::parseConfiguration(asio,recoveryParsed).isEmpty()&&!recoveryParsed.audio.asioRecoveryGuard.enabled);
            check("legacy WASAPI without guard remains compatible and clears the guarded ASIO backend",
                SystemRoute::parseConfiguration(root,recoveryParsed).isEmpty()
                &&recoveryParsed.audio.outputBackend==WasapiBackend::OutputBackend::wasapi&&!recoveryParsed.audio.asioRecoveryGuard.enabled);
        }
        check("legacy parse clears ASIO backend identity", SystemRoute::parseConfiguration(root, parsed).isEmpty()
            && parsed.audio.outputBackend == aura::WasapiBackend::OutputBackend::wasapi && parsed.audio.asioDriverId.empty());
        auto orphan = root.clone(); orphan.getDynamicObject()->setProperty("asioDriverId", fields->getProperty("asioDriverId"));
        check("WASAPI configuration rejects orphan driver identity", SystemRoute::parseConfiguration(orphan, parsed).isNotEmpty());
    }
    {
        auto duplex = root.clone(); auto* fields = duplex.getDynamicObject();
        fields->setProperty("sourceMode", "asio-input"); fields->setProperty("sourceId", "");
        fields->setProperty("outputBackend", "asio"); fields->setProperty("outputId", "");
        fields->setProperty("outputMode", "shared"); fields->setProperty("outputFormat", "auto");
        fields->setProperty("asioDriverId", "{5AF0A297-63D3-43D5-BCAD-838C1494D3B7}");
        fields->setProperty("asioLeftChannel", 0); fields->setProperty("asioRightChannel", 1);
        fields->setProperty("asioInputLeftChannel", 4); fields->setProperty("asioInputRightChannel", 5);
        fields->setProperty("periodFrames", 384); fields->setProperty("workerQuanta", 2);
        fields->setProperty("prefillFrames", 0); fields->setProperty("exclusiveInput", false);
        SystemRoute::Configuration native;
        check("explicit same-provider ASIO input derives capture without any MM identity or prefill",
            SystemRoute::parseConfiguration(duplex, native).isEmpty() && native.audio.asioCaptureInput
            && native.audio.captureId.empty() && native.audio.renderId.empty()
            && native.audio.outputBackend == WasapiBackend::OutputBackend::asio
            && native.audio.asioInputLeftChannel == 4 && native.audio.asioInputRightChannel == 5
            && native.audio.asioLeftChannel == 0 && native.audio.asioRightChannel == 1
            && !native.audio.loopback && !native.audio.loopbackKeepAlive && !native.audio.exclusiveInput
            && native.audio.targetInputFrames == 0 && !native.entryGated && native.asioSystemEntry.isVoid());
        const auto rejected = [&](const juce::var& request)
        {
            return SystemRoute::parseConfiguration(request, native).isNotEmpty()
                && native.audio.asioCaptureInput && native.audio.captureId.empty() && native.audio.renderId.empty()
                && native.audio.asioDriverId == L"{5AF0A297-63D3-43D5-BCAD-838C1494D3B7}"
                && native.audio.asioInputLeftChannel == 4 && native.audio.asioInputRightChannel == 5
                && native.audio.asioLeftChannel == 0 && native.audio.asioRightChannel == 1
                && native.audio.outputPeriodFrames == 384 && native.audio.workerQuanta == 2 && native.audio.targetInputFrames == 0
                && native.session == session && native.runSeconds == 60;
        };
        const auto rejectedField = [&](const char* key, const juce::var& value)
        { auto invalid = duplex.clone(); invalid.getDynamicObject()->setProperty(key, value); return rejected(invalid); };
        for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel"})
        {
            auto missing = duplex.clone(); missing.getDynamicObject()->removeProperty(key);
            check("same-provider input requires both explicit native input indices", rejected(missing));
            bool strict = true;
            for (const auto& value : {juce::var(), juce::var(false), juce::var("4"), juce::var(4.0),
                juce::var(-1), juce::var(4096), juce::var(juce::int64(4294967300LL))})
                strict &= rejectedField(key, value);
            check("same-provider indices reject null bool text floating negative and overflow without mutating request", strict);
        }
        check("same-provider input rejects a duplicated native pair", rejectedField("asioInputRightChannel", 4));
        for (const auto* key : {"sourceId", "outputId", "prefillFrames", "sourceMode"})
        {
            auto missing = duplex.clone(); missing.getDynamicObject()->removeProperty(key);
            check("same-provider route requires its explicit empty identities zero prefill and source mode", rejected(missing));
        }
        check("same-provider source cannot bind a Windows endpoint or coerce an empty identity",
            rejectedField("sourceId", "Windows-capture") && rejectedField("sourceId", false) && rejectedField("sourceId", 0)
            && rejectedField("outputId", "Windows-render"));
        check("same-provider route rejects legacy nonzero prefill and floating zero",
            rejectedField("prefillFrames", 512) && rejectedField("prefillFrames", 0.0));
        check("same-provider input cannot target WASAPI or a null provider",
            rejectedField("outputBackend", "wasapi") && rejectedField("asioDriverId", "{00000000-0000-0000-0000-000000000000}"));
        check("same-provider ASIO retains native output format and shared mode contract",
            rejectedField("outputMode", "exclusive") && rejectedField("outputMode", "shared-raw") && rejectedField("outputFormat", "pcm24-in32"));
        for (const auto* key : {"exclusiveInput", "stereoDownmix", "inputPcm24In32", "highQualitySrc", "experimentalClockRate", "retainStartupReserve", "entryGate"})
            check("same-provider input rejects active Windows capture clock and staged-entry options", rejectedField(key, true));
        check("same-provider input rejects independent rate period and WASAPI PCM trace",
            rejectedField("inputSampleRate", 48000) && rejectedField("inputPeriodFrames", 384) && rejectedField("timingTraceSeconds", 8));
        check("same-provider input rejects output-only recovery and MM system-entry records",
            rejectedField("asioRecoveryGuard", juce::var(new juce::DynamicObject()))
            && rejectedField("asioSystemEntry", juce::var(new juce::DynamicObject())));
        check("same-provider capture cannot be enabled by a redundant JSON switch", rejectedField("asioCaptureInput", true));
        check("same-provider reserve must contain the entire native ceil burst", rejectedField("workerQuanta", 1));
        auto oversized = duplex.clone(); oversized.getDynamicObject()->setProperty("periodFrames", 8192);
        oversized.getDynamicObject()->setProperty("workerQuanta", 31);
        check("native8192 cannot fit the protocol reserved31 limit", rejected(oversized));
        oversized.getDynamicObject()->setProperty("workerQuanta", 32);
        check("same-provider mode cannot widen the transport reserve limit", rejected(oversized));
        auto orphan = root.clone(); orphan.getDynamicObject()->setProperty("asioInputLeftChannel", 4);
        check("WASAPI rejects orphan native input-index fields", rejected(orphan));
        orphan = duplex.clone(); orphan.getDynamicObject()->setProperty("sourceMode", "capture");
        orphan.getDynamicObject()->setProperty("sourceId", "Windows-capture"); orphan.getDynamicObject()->setProperty("prefillFrames", 2048);
        check("legacy ASIO capture rejects native input-index fields", rejected(orphan));
        orphan.getDynamicObject()->setProperty("sourceMode", "loopback");
        check("legacy ASIO loopback rejects native input-index fields", rejected(orphan));
        auto boundary = duplex.clone(); boundary.getDynamicObject()->setProperty("asioInputLeftChannel", juce::int64(4095));
        boundary.getDynamicObject()->setProperty("asioInputRightChannel", juce::int64(0));
        boundary.getDynamicObject()->setProperty("periodFrames", 7936); boundary.getDynamicObject()->setProperty("workerQuanta", 31);
        SystemRoute::Configuration boundaryParsed;
        check("native pair endpoints and a complete31-quantum burst parse without hardware access",
            SystemRoute::parseConfiguration(boundary, boundaryParsed).isEmpty()
            && boundaryParsed.audio.asioInputLeftChannel == 4095 && boundaryParsed.audio.asioInputRightChannel == 0);
        boundary.getDynamicObject()->setProperty("periodFrames", 7937);
        check("one frame beyond31 complete quanta rejects without rounding down", rejected(boundary));
        auto canonical = duplex.clone();
        for (const auto* key : {"exclusiveInput", "stereoDownmix", "inputPcm24In32", "highQualitySrc", "experimentalClockRate", "retainStartupReserve", "entryGate"})
            canonical.getDynamicObject()->setProperty(key, false);
        for (const auto* key : {"inputSampleRate", "inputPeriodFrames", "timingTraceSeconds"}) canonical.getDynamicObject()->setProperty(key, 0);
        check("canonical false Windows options and zero independent input requests remain inactive",
            SystemRoute::parseConfiguration(canonical, boundaryParsed).isEmpty() && boundaryParsed.audio.asioCaptureInput
            && !boundaryParsed.audio.highQualitySrc && !boundaryParsed.audio.experimentalClockRate && !boundaryParsed.entryGated);
        WasapiBackend::Config validated;
        check("same-provider preflight accepts native identity without MM binding or source prefill",
            SUCCEEDED(WasapiBackend::validateRoute(native.audio, validated)) && validated.asioCaptureInput
            && validated.captureId.empty() && validated.renderId.empty() && validated.targetInputFrames == 0
            && validated.asioInputLeftChannel == 4 && validated.asioInputRightChannel == 5);
        const auto initial = aura::SystemRouteStatusTests::asioInputPublication(native, false);
        const auto observed = aura::SystemRouteStatusTests::asioInputPublication(native, true);
        check("native input status keeps distinct pair identity and unknown preparation counters before first callback",
            initial["sourceMode"].toString() == "asio-input" && initial["sourceId"].isString() && initial["sourceId"].toString().isEmpty()
            && int(initial["asioInputLeftChannel"]) == 4 && int(initial["asioInputRightChannel"]) == 5
            && !bool(initial["asioInputLatencyKnown"]) && int(initial["asioInputLatencyFrames"]) == 0
            && int(initial["asioInputPaddingFrames"]) == 0 && juce::int64(initial["asioAcceptedInputFrames"]) == 0);
        check("native input status publishes actual latency prefix accepted frames and no SRC identity",
            observed["phase"].toString() == "running" && bool(observed["asioInputLatencyKnown"])
            && int(observed["asioInputLatencyFrames"]) == 37 && int(observed["asioInputPaddingFrames"]) == 128
            && juce::int64(observed["asioAcceptedInputFrames"]) == 768 && int(observed["asioLeftChannel"]) == 0
            && int(observed["asioRightChannel"]) == 1 && observed["clockFrameUnit"].toString() == "native-asio-input"
            && !bool(observed["fixedSrcActive"]) && int(observed["clockStatus"]) == int(aura::ClockBridge::Status::unprepared)
            && observed["capturePcmScope"].toString().contains("same-provider ASIO") && !observed.hasProperty("asioCaptureInput"));
        const auto statusFile = directory.getChildFile("native-asio-status.json");
        const auto reads = [&](const juce::var& value, bool accepted)
        {
            if (!statusFile.replaceWithText(juce::JSON::toString(value))) return false;
            juce::String error; const auto read = SystemRoute::readStatus(statusFile, error);
            return accepted ? error.isEmpty() && read["sourceMode"].toString() == "asio-input"
                && read["asioInputLeftChannel"] == value["asioInputLeftChannel"] && read["asioInputRightChannel"] == value["asioInputRightChannel"]
                : error.isNotEmpty() && read.isVoid();
        };
        check("new native status roundtrips both unprepared and prepared records through the locked reader", reads(initial, true) && reads(observed, true));
        for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel", "asioInputLatencyKnown", "asioInputLatencyFrames", "asioInputPaddingFrames", "asioAcceptedInputFrames"})
        {
            auto missing = observed.clone(); missing.getDynamicObject()->removeProperty(key);
            check("native input status rejects each missing conditional identity or preparation field", reads(missing, false));
        }
        const auto rejectsStatus = [&](const char* key, const juce::var& value)
        { auto invalid = observed.clone(); invalid.getDynamicObject()->setProperty(key, value); return reads(invalid, false); };
        check("native status rejects changed mode Windows identity provider format and prefill semantics",
            rejectsStatus("sourceMode", "capture") && rejectsStatus("sourceId", "Windows-capture")
            && rejectsStatus("sourceId", false) && rejectsStatus("outputBackend", "wasapi")
            && rejectsStatus("outputMode", "exclusive") && rejectsStatus("requestedOutputFormat", "float32")
            && rejectsStatus("prefillFrames", 512) && rejectsStatus("clockFrameUnit", "raw-input"));
        check("native status validates integer stereo indices and latency counter types without coercion",
            rejectsStatus("asioInputRightChannel", 4) && rejectsStatus("asioInputLeftChannel", 4.0)
            && rejectsStatus("asioInputLeftChannel", 4096) && rejectsStatus("asioInputLatencyKnown", 1)
            && rejectsStatus("asioInputLatencyFrames", -1) && rejectsStatus("asioInputPaddingFrames", 256)
            && rejectsStatus("asioAcceptedInputFrames", -1) && rejectsStatus("asioAcceptedInputFrames", "768")
            && rejectsStatus("exclusiveInput", 0) && rejectsStatus("highQualitySrc", true));
        auto entry = duplex.clone(); auto* pair = new juce::DynamicObject;
        pair->setProperty("sourceMode", "asio-input"); pair->setProperty("captureId", "logical-playback");
        pair->setProperty("targetRenderId", "logical-playback"); pair->setProperty("fallbackRenderId", "physical-playback");
        for (const auto* key : {"asioDriverId", "asioLeftChannel", "asioRightChannel", "asioInputLeftChannel", "asioInputRightChannel", "sampleRate", "periodFrames"})
            pair->setProperty(key, duplex[key]);
        const juce::var nativePair(pair);
        entry.getDynamicObject()->setProperty("asioSystemEntry", nativePair); entry.getDynamicObject()->setProperty("entryGate", true);
        SystemRoute::Configuration entryParsed;
        check("native system entry uses exactly eleven explicit fields and a separate logical lease mode",
            pair->getProperties().size() == 11 && aura::validAsioSystemEntry(nativePair)
            && aura::asioSystemEntrySourceMode(nativePair) == "asio-input" && aura::asioSystemEntryLeaseMode(nativePair) == "loopback"
            && SystemRoute::parseConfiguration(entry, entryParsed).isEmpty() && entryParsed.entryGated
            && entryParsed.audio.entryGate == nullptr && entryParsed.audio.asioCaptureInput
            && entryParsed.audio.captureId.empty() && entryParsed.audio.renderId.empty()
            && entryParsed.audio.systemTargetRenderId == L"logical-playback" && entryParsed.audio.systemFallbackRenderId == L"physical-playback"
            && !entryParsed.audio.loopback && !entryParsed.audio.loopbackKeepAlive && entryParsed.audio.targetInputFrames == 0);
        const auto rejectedBinding = [&](const char* key, const juce::var& value)
        { auto invalid = entry.clone(); invalid["asioSystemEntry"].getDynamicObject()->setProperty(key, value); return rejected(invalid); };
        check("native system entry requires the exact independently selected input and output tuple",
            rejectedBinding("asioInputLeftChannel", 6) && rejectedBinding("asioInputRightChannel", 7)
            && rejectedBinding("asioLeftChannel", 2) && rejectedBinding("asioRightChannel", 3)
            && rejectedBinding("asioDriverId", "{01234567-89AB-CDEF-0123-456789ABCDEF}")
            && rejectedBinding("sampleRate", 96000) && rejectedBinding("periodFrames", 512));
        check("native logical bus must equal its target and differ from the fallback",
            rejectedBinding("captureId", "other-playback") && rejectedBinding("fallbackRenderId", "logical-playback")
            && rejectedBinding("sourceMode", "loopback") && rejectedBinding("sourceMode", "capture"));
        for (const auto* key : {"sourceMode", "asioInputLeftChannel", "asioInputRightChannel"})
        {
            auto invalid = entry.clone(); invalid["asioSystemEntry"].getDynamicObject()->removeProperty(key);
            check("native system entry refuses each missing conditional binding identity", rejected(invalid)
                && aura::asioSystemEntryLeaseMode(invalid["asioSystemEntry"]).isEmpty());
        }
        check("native binding input indices retain strict integer range and stereo validation",
            rejectedBinding("asioInputLeftChannel", 4.0) && rejectedBinding("asioInputLeftChannel", "4")
            && rejectedBinding("asioInputLeftChannel", -1) && rejectedBinding("asioInputLeftChannel", 4096)
            && rejectedBinding("asioInputRightChannel", 4));
        auto invalidEntry = entry.clone(); invalidEntry.getDynamicObject()->setProperty("entryGate", false);
        check("native typed binding cannot bypass its staged grant", rejected(invalidEntry));
        invalidEntry = entry.clone(); invalidEntry.getDynamicObject()->removeProperty("entryGate");
        check("native typed binding refuses an absent staged grant", rejected(invalidEntry));
        invalidEntry = entry.clone(); invalidEntry.getDynamicObject()->setProperty("sourceId", "logical-playback");
        check("native route never substitutes its logical Windows bus for native source identity", rejected(invalidEntry));
        invalidEntry = entry.clone(); invalidEntry["asioSystemEntry"].getDynamicObject()->setProperty("implicitMapping", true);
        check("native binding refuses an extra mapping property", rejected(invalidEntry));
        invalidEntry = entry.clone(); invalidEntry.getDynamicObject()->setProperty("asioRecoveryGuard", juce::var(new juce::DynamicObject()));
        check("native system entry cannot use the output-only recovery guard", rejected(invalidEntry));
        auto changedPair = nativePair.clone(); changedPair.getDynamicObject()->setProperty("asioInputLeftChannel", 6);
        check("native binding equality includes the independently selected input pair",
            aura::sameAsioSystemEntry(nativePair, nativePair.clone()) && !aura::sameAsioSystemEntry(nativePair, changedPair));
        const auto entryArmed = aura::SystemRouteStatusTests::asioInputPublication(entryParsed, false);
        const auto entryRunning = aura::SystemRouteStatusTests::asioInputPublication(entryParsed, true);
        check("native pre-open status truthfully publishes an armed renderer without native capture preparation",
            !bool(entryArmed["capturePrepared"]) && bool(entryArmed["renderArmed"])
            && !bool(entryArmed["captureEverStarted"]) && !bool(entryArmed["renderEverStarted"])
            && !bool(entryArmed["keepAliveEverStarted"]) && entryArmed["entryStage"].toString() == "asio-before-open"
            && reads(entryArmed, true) && reads(entryRunning, true));
        const auto rejectsEntryStatus = [&](const char* key, const juce::var& value)
        { auto invalid = entryRunning.clone(); invalid.getDynamicObject()->setProperty(key, value); return reads(invalid, false); };
        check("bound native status requires gate and exact source input output rate and native period",
            rejectsEntryStatus("entryGate", "") && rejectsEntryStatus("asioSystemEntry", juce::var{})
            && rejectsEntryStatus("sourceId", "logical-playback") && rejectsEntryStatus("sourceMode", "loopback")
            && rejectsEntryStatus("asioInputLeftChannel", 6) && rejectsEntryStatus("asioInputRightChannel", 7)
            && rejectsEntryStatus("asioLeftChannel", 2) && rejectsEntryStatus("asioRightChannel", 3)
            && rejectsEntryStatus("outputRate", 96000) && rejectsEntryStatus("actualPeriodFrames", 512));
        auto statusWithoutBinding = entryRunning.clone(); statusWithoutBinding.getDynamicObject()->removeProperty("asioSystemEntry");
        check("native entry gate cannot survive a missing typed binding", reads(statusWithoutBinding, false));
        auto missingSystemLeg = entryParsed.audio; missingSystemLeg.systemFallbackRenderId.clear();
        WasapiBackend::Config ignored;
        check("native preflight rejects a partial logical MM pairing before endpoint access",
            WasapiBackend::validateRoute(missingSystemLeg, ignored) == E_INVALIDARG);
        missingSystemLeg = entryParsed.audio; missingSystemLeg.systemFallbackRenderId = missingSystemLeg.systemTargetRenderId;
        check("native preflight refuses an aliased logical target and handback endpoint before endpoint access",
            WasapiBackend::validateRoute(missingSystemLeg, ignored) == E_INVALIDARG);
        {
            WasapiBackend unopened; aura::transport::Shared emptyChannel{};
            check("actual native system backend start still refuses a missing grant event before opening audio",
                !unopened.start(entryParsed.audio, emptyChannel));
        }
        auto legacy = root.clone(); SystemRoute::Configuration legacyParsed = native;
        check("legacy parse clears the selected native input mode and pair", SystemRoute::parseConfiguration(legacy, legacyParsed).isEmpty()
            && !legacyParsed.audio.asioCaptureInput && legacyParsed.audio.asioInputLeftChannel == 0 && legacyParsed.audio.asioInputRightChannel == 1);
        const auto legacyStatus = aura::SystemRouteStatusTests::asioInputPublication(legacyParsed, false);
        statusFile.replaceWithText(juce::JSON::toString(legacyStatus)); juce::String error;
        const auto readLegacy = SystemRoute::readStatus(statusFile, error);
        check("legacy route status remains readable and publishes no conditional ASIO input fields", error.isEmpty()
            && readLegacy["sourceMode"].toString() == "loopback" && !readLegacy.hasProperty("asioInputLeftChannel")
            && !readLegacy.hasProperty("asioAcceptedInputFrames"));
    }
    auto trace = root.clone();
    {
        const auto stop = CreateEventW(nullptr, TRUE, FALSE, nullptr), gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<bool> armed{false}; int opens = 0;
        const auto nativeOpen = [&]() -> int32_t { ++opens; return E_FAIL; };
        check("denied ASIO grant does not initialize selected driver", aura::WasapiBackend::openAsioAfterEntryPermission(stop, gate, armed, nativeOpen, 0)
            == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && opens == 0 && !armed.load());
        SetEvent(stop); SetEvent(gate);
        check("cancel wins over simultaneous ASIO grant without opening driver", aura::WasapiBackend::openAsioAfterEntryPermission(stop, gate, armed, nativeOpen, 0)
            == E_ABORT && opens == 0 && !armed.load());
        ResetEvent(stop);
        check("granted ASIO open runs once and preserves actual native failure", aura::WasapiBackend::openAsioAfterEntryPermission(stop, gate, armed, nativeOpen, 0)
            == E_FAIL && opens == 1 && !armed.load());
        CloseHandle(stop); CloseHandle(gate);
    }
    // Contract fixture for the production startup waits, not a native endpoint
    // test: source preparation completes without requiring source PCM or Start.
    for (int outcome = 0; outcome != 3; ++outcome)
    {
        const auto stop = CreateEventW(nullptr, TRUE, FALSE, nullptr), gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const auto preparedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr), renderEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<bool> prepared{false}, rendered{false}, armed{false};
        std::atomic<int> opens{0}, sourceStarts{0}, keepAliveStarts{0};
        HRESULT sourceResult = E_PENDING, renderResult = E_PENDING;
        std::thread sourceThread([&]
        {
            prepared.store(true, std::memory_order_release); SetEvent(preparedEvent);
            sourceResult = aura::waitForStartupPeer(stop, renderEvent, rendered, 2000);
            if (SUCCEEDED(sourceResult)) { ++sourceStarts; ++keepAliveStarts; }
        });
        std::thread renderThread([&]
        {
            renderResult = aura::waitForStartupPeer(stop, preparedEvent, prepared, 2000);
            if (SUCCEEDED(renderResult)) renderResult = aura::WasapiBackend::openAsioAfterEntryPermission(stop, gate, armed, [&]() -> int32_t
            { ++opens; return outcome == 2 ? E_FAIL : S_OK; }, 2000);
            if (SUCCEEDED(renderResult)) { rendered.store(true, std::memory_order_release); SetEvent(renderEvent); }
            else SetEvent(stop);
        });
        const auto deadline = GetTickCount64() + 1000;
        while (!armed.load(std::memory_order_acquire) && GetTickCount64() < deadline) SwitchToThread();
        check("prepared loopback contract waits for grant without native open or source/keepalive Start", armed.load()
            && prepared.load() && opens.load() == 0 && sourceStarts.load() == 0 && keepAliveStarts.load() == 0);
        if (outcome == 1) SetEvent(stop);
        SetEvent(gate); renderThread.join(); sourceThread.join();
        if (outcome == 0)
            check("granted startup contract has no circular dependency on source packets", renderResult == S_OK && sourceResult == S_OK
                && opens.load() == 1 && sourceStarts.load() == 1 && keepAliveStarts.load() == 1);
        else
            check("cancel or native-open failure cannot release loopback or keepalive Start", FAILED(renderResult) && FAILED(sourceResult)
                && opens.load() == (outcome == 2 ? 1 : 0) && sourceStarts.load() == 0 && keepAliveStarts.load() == 0);
        CloseHandle(stop); CloseHandle(gate); CloseHandle(preparedEvent); CloseHandle(renderEvent);
    }
    {
        // Bypass endpoint preflight to exercise errors on both actual backend
        // setup threads. No endpoint with either fabricated ID can start.
        auto channel = std::make_unique<aura::transport::Shared>();
        channel->ownerPid = GetCurrentProcessId();
        channel->preparedSampleRate = channel->sampleRate;
        channel->historyKind = aura::transport::HistoryKind::finite;
        InterlockedExchange(&channel->ready, 1);
        WasapiBackend::Config shared;
        shared.captureId = L"{0.0.0.00000000}.{00000000-0000-4000-8000-000000000003}";
        shared.renderId = L"{0.0.0.00000000}.{00000000-0000-4000-8000-000000000004}";
        shared.loopback = true;
        WasapiBackend backend;
        const bool launched = backend.start(shared, *channel);
        const auto deadline = GetTickCount64() + 5000;
        auto state = backend.diagnostics();
        while (launched && (state.capturePhase == WasapiBackend::Phase::starting
            || state.renderPhase == WasapiBackend::Phase::starting) && GetTickCount64() < deadline)
        {
            Sleep(5);
            state = backend.diagnostics();
        }
        backend.stop();
        check("shared output does not publish a speculative device error when capture setup fails",
            launched && state.capturePhase == WasapiBackend::Phase::failed && FAILED(state.captureError)
            && state.renderPhase != WasapiBackend::Phase::starting
            && (SUCCEEDED(state.renderError) || state.renderError == E_ABORT)
            && !state.captureStarted && !state.renderStarted && !state.keepAliveStarted);
    }
    for (int seconds : {0, 8, 32, 128})
    {
        trace.getDynamicObject()->setProperty("timingTraceSeconds", seconds);
        check(("bounded PCM trace duration " + juce::String(seconds)).toRawUTF8(), SystemRoute::parseConfiguration(trace, parsed).isEmpty()
            && parsed.audio.timingTraceSeconds == uint32_t(seconds));
    }
    trace.getDynamicObject()->setProperty("timingTraceSeconds", 129);
    check("PCM trace refuses unbounded allocation without changing parsed request",
        SystemRoute::parseConfiguration(trace, parsed).isNotEmpty() && parsed.audio.timingTraceSeconds == 128);
    check("ordinary route keeps PCM recording disabled", SystemRoute::parseConfiguration(root, parsed).isEmpty()
        && parsed.audio.timingTraceSeconds == 0);
    auto precise = root.clone(); precise.getDynamicObject()->setProperty("highQualitySrc", true);
    check("explicit high quality SRC parsed", SystemRoute::parseConfiguration(precise, parsed).isEmpty() && parsed.audio.highQualitySrc);
    precise.getDynamicObject()->setProperty("experimentalClockRate", true);
    check("conflicting SRC modes reject", SystemRoute::parseConfiguration(precise, parsed).isNotEmpty());
    precise.getDynamicObject()->setProperty("experimentalClockRate", false);
    precise.getDynamicObject()->setProperty("highQualitySrc", "true");
    check("text cannot enable precise SRC", SystemRoute::parseConfiguration(precise, parsed).isNotEmpty());
    precise.getDynamicObject()->setProperty("highQualitySrc", true);
    precise.getDynamicObject()->setProperty("prefillFrames", 65537);
    check("oversized precise budget rejected before endpoints", SystemRoute::parseConfiguration(precise, parsed).isNotEmpty());
    check("legacy clears precise SRC", SystemRoute::parseConfiguration(root, parsed).isEmpty() && !parsed.audio.highQualitySrc);
    auto clockExperiment = root.clone(); clockExperiment.getDynamicObject()->setProperty("experimentalClockRate", true);
    check("experimental clock independent explicit opt in", SystemRoute::parseConfiguration(clockExperiment, parsed).isEmpty() && parsed.audio.experimentalClockRate && !parsed.audio.retainStartupReserve);
    check("legacy parse clears experimental clock", SystemRoute::parseConfiguration(root, parsed).isEmpty() && !parsed.audio.experimentalClockRate);
    clockExperiment.getDynamicObject()->setProperty("experimentalClockRate", "true");
    check("text cannot enable experimental clock", SystemRoute::parseConfiguration(clockExperiment, parsed).isNotEmpty() && !parsed.audio.experimentalClockRate);
    auto retained = root.clone(); retained.getDynamicObject()->setProperty("retainStartupReserve", true);
    check("startup reserve requires explicit opt in", SystemRoute::parseConfiguration(retained, parsed).isEmpty() && parsed.audio.retainStartupReserve);
    check("legacy route clears retained startup policy", SystemRoute::parseConfiguration(root, parsed).isEmpty() && !parsed.audio.retainStartupReserve);
    retained.getDynamicObject()->setProperty("retainStartupReserve", "true");
    check("text cannot enable startup reserve", SystemRoute::parseConfiguration(retained, parsed).isNotEmpty() && !parsed.audio.retainStartupReserve);
    auto downmix = root.clone(); downmix.getDynamicObject()->setProperty("stereoDownmix", true);
    check("shared loopback explicit stereo downmix parses", SystemRoute::parseConfiguration(downmix, parsed).isEmpty()
        && parsed.audio.stereoDownmix && parsed.audio.loopback);
    downmix.getDynamicObject()->setProperty("sourceMode", "capture");
    check("shared capture explicit stereo downmix parses", SystemRoute::parseConfiguration(downmix, parsed).isEmpty()
        && parsed.audio.stereoDownmix && !parsed.audio.loopback);
    downmix.getDynamicObject()->setProperty("exclusiveInput", true);
    check("exclusive input cannot enable downmix", SystemRoute::parseConfiguration(downmix, parsed).isNotEmpty());
    downmix.getDynamicObject()->setProperty("exclusiveInput", false);
    downmix.getDynamicObject()->setProperty("stereoDownmix", "true");
    check("text cannot enable downmix", SystemRoute::parseConfiguration(downmix, parsed).isNotEmpty());
    check("legacy parse clears downmix", SystemRoute::parseConfiguration(root, parsed).isEmpty() && !parsed.audio.stereoDownmix);
    auto direct = root.clone(); direct.getDynamicObject()->setProperty("sourceMode", "capture");
    auto exclusiveReceiver = direct.clone();
    exclusiveReceiver.getDynamicObject()->setProperty("exclusiveInput", true);
    exclusiveReceiver.getDynamicObject()->setProperty("inputPeriodFrames", 512);
    check("exclusive receiver preserves exact PCM24 request and input buffer without changing output",
        SystemRoute::parseConfiguration(exclusiveReceiver, parsed).isEmpty()
        && parsed.audio.exclusiveInput && !parsed.audio.loopback && parsed.audio.inputPeriodFrames == 512
        && parsed.audio.exclusiveOutput && parsed.audio.outputRate == 48000);
    check("legacy exclusive receiver retains packed PCM24 representation", !parsed.audio.inputPcm24In32);
    check("legacy exclusive receiver retains mix-derived input rate", parsed.audio.inputSampleRate == 0);
    auto rateReceiver = exclusiveReceiver.clone();
    for (uint32_t rate : aura::audioSampleRates)
    {
        rateReceiver.getDynamicObject()->setProperty("inputSampleRate", int(rate));
        check("nominal exclusive input rate survives JSON without changing output/buffer/representation",
            SystemRoute::parseConfiguration(juce::JSON::parse(juce::JSON::toString(rateReceiver)), parsed).isEmpty()
            && parsed.audio.inputSampleRate == rate && parsed.audio.outputRate == 48000
            && parsed.audio.inputPeriodFrames == 512 && !parsed.audio.inputPcm24In32
            && parsed.audio.exclusiveInput && !parsed.audio.loopback);
    }
    const auto lastAcceptedInputRate = parsed.audio.inputSampleRate;
    for (const auto& invalid : {juce::var(-1), juce::var(12345), juce::var(768000), juce::var(192000.0),
             juce::var("192000"), juce::var(true), juce::var()})
    {
        rateReceiver.getDynamicObject()->setProperty("inputSampleRate", invalid);
        check("invalid or non-integer explicit input rate rejects without altering accepted request",
            SystemRoute::parseConfiguration(rateReceiver, parsed).isNotEmpty() && parsed.audio.inputSampleRate == lastAcceptedInputRate);
    }
    rateReceiver.getDynamicObject()->setProperty("inputSampleRate", 192000);
    rateReceiver.getDynamicObject()->setProperty("exclusiveInput", false);
    rateReceiver.getDynamicObject()->setProperty("inputPeriodFrames", 0);
    check("shared capture rejects explicit rate even with no exclusive period",
        SystemRoute::parseConfiguration(rateReceiver, parsed).isNotEmpty());
    rateReceiver.getDynamicObject()->setProperty("exclusiveInput", true);
    rateReceiver.getDynamicObject()->setProperty("sourceMode", "loopback");
    check("loopback rejects explicit input rate rather than changing engine format",
        SystemRoute::parseConfiguration(rateReceiver, parsed).isNotEmpty());
    rateReceiver = exclusiveReceiver.clone(); rateReceiver.getDynamicObject()->setProperty("inputSampleRate", 0);
    check("explicit zero selects legacy mix-derived input rate",
        SystemRoute::parseConfiguration(rateReceiver, parsed).isEmpty() && parsed.audio.inputSampleRate == 0);
    rateReceiver.getDynamicObject()->setProperty("inputSampleRate", 192000);
    check("old configuration clears preceding explicit input rate",
        SystemRoute::parseConfiguration(rateReceiver, parsed).isEmpty() && parsed.audio.inputSampleRate == 192000
        && SystemRoute::parseConfiguration(root, parsed).isEmpty() && parsed.audio.inputSampleRate == 0);
    auto paddedReceiver = exclusiveReceiver.clone();
    paddedReceiver.getDynamicObject()->setProperty("inputPcm24In32", true);
    check("explicit PCM24 in 32-bit input survives serialized parsing without changing route requests",
        SystemRoute::parseConfiguration(juce::JSON::parse(juce::JSON::toString(paddedReceiver)), parsed).isEmpty()
        && parsed.audio.inputPcm24In32 && parsed.audio.exclusiveInput && !parsed.audio.loopback
        && parsed.audio.inputPeriodFrames == 512 && parsed.audio.exclusiveOutput && parsed.audio.outputRate == 48000
        && parsed.audio.captureId == direct["sourceId"].toString().toWideCharPointer()
        && parsed.audio.renderId == direct["outputId"].toString().toWideCharPointer()
        && parsed.audio.workerQuanta == 3 && parsed.audio.targetInputFrames == 2048);
    auto invalidPaddedReceiver = paddedReceiver.clone();
    invalidPaddedReceiver.getDynamicObject()->setProperty("exclusiveInput", false);
    invalidPaddedReceiver.getDynamicObject()->setProperty("inputPeriodFrames", 0);
    check("shared capture refuses PCM24 in 32-bit request even without an exclusive period",
        SystemRoute::parseConfiguration(invalidPaddedReceiver, parsed).isNotEmpty() && parsed.audio.inputPcm24In32);
    invalidPaddedReceiver = paddedReceiver.clone();
    invalidPaddedReceiver.getDynamicObject()->setProperty("sourceMode", "loopback");
    check("render loopback refuses PCM24 in 32-bit input instead of sharing",
        SystemRoute::parseConfiguration(invalidPaddedReceiver, parsed).isNotEmpty());
    for (const auto& invalid : {juce::var("true"), juce::var(1), juce::var()})
    {
        invalidPaddedReceiver = paddedReceiver.clone();
        invalidPaddedReceiver.getDynamicObject()->setProperty("inputPcm24In32", invalid);
        check("non-boolean PCM24 in 32-bit input request rejects",
            SystemRoute::parseConfiguration(invalidPaddedReceiver, parsed).isNotEmpty());
    }
    paddedReceiver.getDynamicObject()->setProperty("inputPcm24In32", false);
    check("explicit false restores packed PCM24 input representation",
        SystemRoute::parseConfiguration(paddedReceiver, parsed).isEmpty() && !parsed.audio.inputPcm24In32
        && parsed.audio.exclusiveInput && parsed.audio.inputPeriodFrames == 512);
    paddedReceiver.getDynamicObject()->setProperty("inputPcm24In32", true);
    check("legacy configuration clears preceding PCM24 in 32-bit input request",
        SystemRoute::parseConfiguration(paddedReceiver, parsed).isEmpty() && parsed.audio.inputPcm24In32
        && SystemRoute::parseConfiguration(root, parsed).isEmpty() && !parsed.audio.inputPcm24In32);
    exclusiveReceiver.getDynamicObject()->setProperty("sourceMode", "loopback");
    check("exclusive receiver refuses loopback instead of silently sharing",
        SystemRoute::parseConfiguration(exclusiveReceiver, parsed).isNotEmpty());
    exclusiveReceiver.getDynamicObject()->setProperty("sourceMode", "capture");
    exclusiveReceiver.getDynamicObject()->setProperty("exclusiveInput", false);
    check("shared receiver refuses an exclusive period instead of silently ignoring it",
        SystemRoute::parseConfiguration(exclusiveReceiver, parsed).isNotEmpty());
    exclusiveReceiver.getDynamicObject()->setProperty("exclusiveInput", "true");
    check("text cannot enable exclusive receiver", SystemRoute::parseConfiguration(exclusiveReceiver, parsed).isNotEmpty());
    check("explicit capture keeps endpoint request and disables loopback keepalive", SystemRoute::parseConfiguration(direct, parsed).isEmpty()
        && !parsed.audio.loopback && !parsed.audio.loopbackKeepAlive && !parsed.audio.exclusiveInput && !parsed.audio.inputPeriodFrames
        && parsed.audio.captureId == root["sourceId"].toString().toWideCharPointer()
        && parsed.audio.exclusiveOutput && parsed.audio.outputRate == 48000);
    direct.getDynamicObject()->setProperty("sourceMode", "loopback");
    check("explicit loopback restores loopback and keepalive", SystemRoute::parseConfiguration(direct, parsed).isEmpty()
        && parsed.audio.loopback && parsed.audio.loopbackKeepAlive);
    check("legacy parse after direct request retains legacy mode", SystemRoute::parseConfiguration(root, parsed).isEmpty()
        && parsed.audio.loopback && parsed.audio.loopbackKeepAlive);
    for (const auto& mode : {juce::var(""), juce::var("automatic"), juce::var(1), juce::var()})
    {
        auto bad = root.clone(); bad.getDynamicObject()->setProperty("sourceMode", mode);
        check("invalid or implicit source mode rejects", SystemRoute::parseConfiguration(bad, parsed).isNotEmpty());
    }
    auto gated = root.clone();
    gated.getDynamicObject()->setProperty("sourceMode", "capture");
    gated.getDynamicObject()->setProperty("outputMode", "exclusive");
    gated.getDynamicObject()->setProperty("entryGate", true);
    check("exclusive capture accepts ephemeral entry gate", SystemRoute::parseConfiguration(gated, parsed).isEmpty()
        && parsed.entryGated && parsed.audio.entryGate == nullptr);
    gated.getDynamicObject()->setProperty("sourceMode", "loopback");
    check("exclusive loopback accepts ephemeral gate without opening a stream", SystemRoute::parseConfiguration(gated, parsed).isEmpty()
        && parsed.entryGated && parsed.audio.loopback && parsed.audio.loopbackKeepAlive && parsed.audio.entryGate == nullptr);
    gated.getDynamicObject()->setProperty("outputMode", "shared");
    check("loopback gate refuses shared output", SystemRoute::parseConfiguration(gated, parsed).isNotEmpty());
    gated.getDynamicObject()->setProperty("outputMode", "shared-raw");
    check("loopback gate refuses RAW output", SystemRoute::parseConfiguration(gated, parsed).isNotEmpty());
    gated.getDynamicObject()->setProperty("sourceMode", "capture");
    gated.getDynamicObject()->setProperty("outputMode", "shared");
    check("entry gate refuses shared output", SystemRoute::parseConfiguration(gated, parsed).isNotEmpty());
    gated.getDynamicObject()->setProperty("outputMode", "shared-raw");
    check("entry gate refuses raw output", SystemRoute::parseConfiguration(gated, parsed).isNotEmpty());
    gated.getDynamicObject()->setProperty("entryGate", "true");
    check("entry gate refuses text opt in", SystemRoute::parseConfiguration(gated, parsed).isNotEmpty());
    check("legacy configuration clears ephemeral gate", SystemRoute::parseConfiguration(root, parsed).isEmpty() && !parsed.entryGated);
    auto continuous = root.clone(); continuous.getDynamicObject()->setProperty("runSeconds", 0);
    check("explicit zero duration accepts continuous route", SystemRoute::parseConfiguration(continuous, parsed).isEmpty()
        && parsed.runSeconds == 0);
    check("continuous route survives elapsed year and explicit stop still drains", aura::SystemRouteStatusTests::continuousLifetime(
        directory.getChildFile("continuous-explicit-stop.json"), true));
    check("finite duration still expires through normal stop after continuous observation", aura::SystemRouteStatusTests::continuousLifetime(
        directory.getChildFile("continuous-bounded-stop.json"), false));
    auto rawConfig = root.clone(); rawConfig.getDynamicObject()->setProperty("outputMode", "shared-raw");
    check("shared RAW route preserves explicit request", SystemRoute::parseConfiguration(rawConfig, parsed).isEmpty()
        && parsed.audio.rawOutput && !parsed.audio.exclusiveOutput);
    rawConfig.getDynamicObject()->setProperty("outputMode", "shared");
    check("ordinary shared parse clears prior RAW request", SystemRoute::parseConfiguration(rawConfig, parsed).isEmpty()
        && !parsed.audio.rawOutput && !parsed.audio.exclusiveOutput);
    for (uint32_t rate : aura::audioSampleRates)
    {
        auto highRate = root.clone(); highRate.getDynamicObject()->setProperty("sampleRate", int(rate));
        check((juce::String("nominal rate preserves exact route request ") + juce::String(rate)).toRawUTF8(),
            SystemRoute::parseConfiguration(highRate, parsed).isEmpty() && parsed.audio.outputRate == rate);
    }
    for (const auto& mutation : std::vector<std::pair<const char*, juce::var>>{
        {"sampleRate", 12345}, {"sampleRate", "48000"}, {"periodFrames", 256.0}, {"periodFrames", 0},
        {"workerQuanta", int(aura::transport::maximumReservedQuanta+1)}, {"prefillFrames", 511}, {"integerDither", 0}, {"runSeconds", -1},
        {"runSeconds", 86401}, {"session", "relative.aura"}, {"outputMode", "ASIO"}, {"sourceId", ""}})
    {
        auto bad = root.clone(); bad.getDynamicObject()->setProperty(mutation.first, mutation.second);
        check((juce::String("reject contract ") + mutation.first + ":" + mutation.second.toString()).toRawUTF8(),
            SystemRoute::parseConfiguration(bad, parsed).isNotEmpty());
    }
    for (int rate : {44100, 48000, 96000})
    {
        auto selected = root.clone(); selected.getDynamicObject()->setProperty("sampleRate", rate);
        check((juce::String("selected route rate reaches backend config ") + juce::String(rate)).toRawUTF8(),
            SystemRoute::parseConfiguration(selected, parsed).isEmpty() && parsed.audio.outputRate == uint32_t(rate));
    }
    auto bad = root.clone(); bad.getDynamicObject()->setProperty("unknown", true);
    check("reject unknown property", SystemRoute::parseConfiguration(bad, parsed).isNotEmpty());
    bad = root.clone(); bad.getDynamicObject()->setProperty("outputId", root["sourceId"].toString().toUpperCase());
    check("reject source output identity ignoring case", SystemRoute::parseConfiguration(bad, parsed).isNotEmpty());
    {
        WasapiBackend::Config config;
        config.captureId = L"YourRack-test-no-capture-device";
        config.renderId = L"YourRack-test-no-render-device";
        check("distinct ordinary shared devices can prepare during worker startup", WasapiBackend::canPrepareBeforeWorker(config));
        auto exclusive = config; exclusive.exclusiveInput = true;
        auto exclusiveOutput = config; exclusiveOutput.exclusiveOutput = true;
        check("shared capture can prepare before the worker for ungated exclusive output",
            WasapiBackend::canPrepareBeforeWorker(exclusiveOutput));
        const auto gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        exclusiveOutput.entryGate = gate;
        auto raw = config; raw.rawOutput = true;
        check("distinct shared capture and RAW output can prepare during worker startup",
            WasapiBackend::canPrepareBeforeWorker(raw));
        auto same = config; same.renderId = config.captureId;
        auto rawWithExclusiveInput = raw; rawWithExclusiveInput.exclusiveInput = true;
        check("exclusive input, guarded output and identical endpoints retain their startup order",
            !WasapiBackend::canPrepareBeforeWorker(exclusive) && !WasapiBackend::canPrepareBeforeWorker(rawWithExclusiveInput)
            && !WasapiBackend::canPrepareBeforeWorker(same) && gate && !WasapiBackend::canPrepareBeforeWorker(exclusiveOutput));
        if (gate) CloseHandle(gate);
        auto channel = std::make_unique<aura::transport::Shared>();
        channel->sampleRate = config.outputRate;
        for (const auto& shared : {config, raw})
        {
            WasapiBackend backend;
            const bool prepared = backend.start(shared, *channel, nullptr, WasapiBackend::WorkerStartup::preparing);
            const bool refused = !backend.completeWorkerPreparation();
            backend.requestDrain();
            backend.stop();
            const auto stopped = backend.diagnostics();
            check(shared.rawOutput ? "RAW preparation without a verified worker cannot start either stream"
                    : "backend preparation without a verified worker cannot release the stream startup gate",
                prepared && refused && !stopped.captureStarted && !stopped.renderStarted && !stopped.keepAliveStarted);
        }
    }
    auto d = WasapiBackend::Diagnostics{};
    {
        aura::transport::WorkerProcess::Snapshot active, other;
        active.processId = 123; active.phase = aura::transport::WorkerProcess::Phase::stopped;
        active.exitCodeValid = true; active.exitCode = 0;
        const auto eligible = [&](const auto& worker, const auto& retired) {
            return SystemRoute::mayRecoverSnapshot("capture-fault", true, true, true, worker, retired);
        };
        check("audio fault can retain clean stopped active worker snapshot", eligible(active,other));
        check("render fault can retain clean stopped active worker snapshot", SystemRoute::mayRecoverSnapshot("render-fault",true,true,true,active,other));
        auto late = WasapiBackend::Diagnostics{};
        late.capturePhase = WasapiBackend::Phase::failed; late.renderPhase = WasapiBackend::Phase::active;
        late.captureError = AUDCLNT_E_DEVICE_INVALIDATED;
        const auto captureFault = aura::SystemRouteStatusTests::lateAudioObservation(late);
        check("late capture device fault retains typed cause and clean snapshot eligibility",
            captureFault["reason"].toString() == "capture-fault" && int(captureFault["error"]) == AUDCLNT_E_DEVICE_INVALIDATED
            && bool(captureFault["everRunning"]) && bool(captureFault["terminal"])
            && SystemRoute::mayRecoverSnapshot(captureFault["reason"].toString(), true, true, true, active, other)
            && !bool(captureFault["captureEverStarted"]) && !bool(captureFault["renderEverStarted"]));
        late.capturePhase = WasapiBackend::Phase::active; late.captureError = S_OK;
        late.renderPhase = WasapiBackend::Phase::failed; late.renderError = AUDCLNT_E_DEVICE_INVALIDATED;
        const auto renderFault = aura::SystemRouteStatusTests::lateAudioObservation(late);
        check("late render device fault retains typed cause and clean snapshot eligibility",
            renderFault["reason"].toString() == "render-fault" && int(renderFault["error"]) == AUDCLNT_E_DEVICE_INVALIDATED
            && bool(renderFault["everRunning"]) && bool(renderFault["terminal"])
            && SystemRoute::mayRecoverSnapshot(renderFault["reason"].toString(), true, true, true, active, other));
        const auto workerFault = aura::SystemRouteStatusTests::lateAudioObservation(late, true);
        check("late audio observation preserves earlier worker fault and refuses recovery",
            workerFault["reason"].toString() == "worker-fault"
            && int(workerFault["error"]) == HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED)
            && !SystemRoute::mayRecoverSnapshot(workerFault["reason"].toString(), true, true, true, active, other));
        late.renderError = S_OK;
        for (const auto ended : {WasapiBackend::Phase::failed, WasapiBackend::Phase::stopped})
        {
            late.renderPhase = ended;
            const auto unknown = aura::SystemRouteStatusTests::lateAudioObservation(late);
            check(ended == WasapiBackend::Phase::failed ? "unknown failed stream keeps generic error and refuses recovery"
                : "unknown stopped stream keeps generic error and refuses recovery",
                unknown["reason"].toString() == "audio-stream-ended" && int(unknown["error"]) == E_FAIL
                && !SystemRoute::mayRecoverSnapshot(unknown["reason"].toString(), true, true, true, active, other));
        }
        check("startup or snapshot absence cannot qualify recovery", !SystemRoute::mayRecoverSnapshot("capture-fault",false,true,true,active,other)
            && !SystemRoute::mayRecoverSnapshot("capture-fault",true,true,false,active,other));
        check("unreleased backend or worker fault cannot qualify recovery", !SystemRoute::mayRecoverSnapshot("capture-fault",true,false,true,active,other)
            && !SystemRoute::mayRecoverSnapshot("worker-fault",true,true,true,active,other));
        auto broken=active; broken.forced=true; check("forced worker refuses recovery",!eligible(broken,other));
        broken=active;broken.exitCode=9; check("plugin worker error refuses recovery",!eligible(broken,other));
        broken=active;broken.cleanupError=5;check("worker cleanup error refuses recovery",!eligible(broken,other));
        broken=active;broken.winError=5;check("worker ownership error refuses recovery",!eligible(broken,other));
        broken=active;broken.cleanupComplete=false;check("worker still owned refuses recovery",!eligible(broken,other));
        broken=active;broken.retainedProcessesExited=false;check("worker descendant still live refuses recovery",!eligible(broken,other));
        broken=active;broken.jobSnapshotsComplete=false;check("incomplete worker job proof refuses recovery",!eligible(broken,other));
        broken=active;broken.exitCodeValid=false;check("unknown worker exit refuses recovery",!eligible(broken,other));
        broken=active;broken.processId=0;check("missing active worker refuses recovery",!eligible(broken,other));
        other=active;other.forced=true;check("forced retired worker refuses recovery",!eligible(active,other));
        other={};active.exitCode=9;active.winError=ERROR_PROCESS_ABORTED;active.sampleRate=48000;
        active.initializationError="Plugin latency or configuration changed; stopped preparation is required.";
        const auto reprepare=[&](const auto& a,const auto& b){return SystemRoute::mayReprepareSnapshot(true,true,a,b);};
        check("distinct clean reprepare may retain stopped state while generic recovery still refuses9",reprepare(active,other)&&!eligible(active,other));
        check("reprepare requires released backend and completed capture fact",!SystemRoute::mayReprepareSnapshot(false,true,active,other)
            &&!SystemRoute::mayReprepareSnapshot(true,false,active,other));
        broken=active;broken.initializationError.clear();check("generic plugin9 cannot masquerade as reprepare",!reprepare(broken,other));
        broken=active;broken.sampleRate=0;check("unacknowledged prepare cannot retain state",!reprepare(broken,other));
        broken=active;broken.winError=ERROR_INVALID_DATA;check("late invalid contract veto survives sticky9",!reprepare(broken,other));
        broken=active;broken.forced=true;check("forced reprepare cannot qualify",!reprepare(broken,other));
        broken=active;broken.retainedProcessesExited=false;check("live descendant prevents reprepare adoption",!reprepare(broken,other));
        broken=active;broken.cleanupError=5;check("reprepare cleanup failure cannot qualify",!reprepare(broken,other));
        other=active;check("faulted other generation cannot qualify reprepare",!reprepare(active,other));
        auto pending=active;pending.exitCodeValid=false;other={};
        WasapiBackend::Diagnostics cleanupAudio{};
        cleanupAudio.externalFault=HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED);
        cleanupAudio.renderError=HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
        const auto cleanup=[&](const auto& a,const auto& b){return SystemRoute::mayWaitForReprepareCleanup(cleanupAudio,a,b);};
        check("reported reprepare allows cleanup before native exit is known",cleanup(pending,other));
        cleanupAudio.renderError=E_FAIL;
        check("render race generic failure does not erase explicit reprepare cleanup cause",cleanup(pending,other));
        cleanupAudio.externalFault=0;check("unattributed render failure keeps short cleanup",!cleanup(pending,other));
        cleanupAudio.externalFault=E_ACCESSDENIED;check("foreign external fault keeps short cleanup",!cleanup(pending,other));
        cleanupAudio.externalFault=HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED);
        cleanupAudio.captureError=E_FAIL;check("independent capture failure keeps short cleanup",!cleanup(pending,other));cleanupAudio.captureError=0;
        cleanupAudio.keepAliveError=E_FAIL;check("keepalive failure keeps short cleanup",!cleanup(pending,other));cleanupAudio.keepAliveError=0;
        cleanupAudio.conversionFailures=1;check("conversion failure keeps short cleanup",!cleanup(pending,other));cleanupAudio.conversionFailures=0;
        broken=pending;broken.initializationError.clear();check("generic worker fault gets no reprepare grace",!cleanup(broken,other));
        broken=pending;broken.exitCodeValid=true;broken.exitCode=10;check("known different worker exit gets no reprepare grace",!cleanup(broken,other));
        broken=pending;broken.forced=true;check("forced owner gets no reprepare grace",!cleanup(broken,other));
        other=pending;check("overlapping worker keeps short cleanup",!cleanup(pending,other));
    }
    {
        auto audio = aura::SystemRouteStatusTests::rejectedCaptureGap();
        aura::transport::WorkerProcess::Snapshot active{}, other{};
        active.phase = aura::transport::WorkerProcess::Phase::ready; active.processId = 123; active.sampleRate = 48000;
        active.cleanupComplete = active.retainedProcessesExited = false;
        const auto eligible = [&] { return SystemRoute::mayWaitForCaptureFaultCleanup(audio, active, other); };
        check("known capture gap with healthy acknowledged DSP permits normal state teardown", eligible());
        audio.externalFault = 0;
        check("capture cleanup also permits the pre-propagation diagnostic state", eligible()); audio.externalFault = E_FAIL;
        audio.captureFault.rejectReason = aura::transport::CaptureContinuity::RejectReason::none;
        check("unattributed capture fault keeps short cleanup", !eligible());
        audio = aura::SystemRouteStatusTests::rejectedCaptureGap(); active.winError = ERROR_PROCESS_ABORTED;
        check("independent worker failure cannot obtain capture cleanup opportunity", !eligible()); active.winError = 0;
        other = active;
        check("unreleased other DSP generation keeps short capture cleanup", !eligible()); other = {};
        audio.externalFault = E_ACCESSDENIED;
        check("external DSP fault cannot inherit capture cleanup opportunity", !eligible()); audio.externalFault = 0;
        audio.keepAliveError = E_FAIL;
        check("independent keepalive failure keeps short capture cleanup", !eligible()); audio.keepAliveError = 0;
        audio.renderError = E_ACCESSDENIED;
        check("independent render error keeps short capture cleanup", !eligible()); audio.renderError = E_FAIL;
        audio.conversionFailures = 1;
        check("conversion failure keeps short capture cleanup", !eligible()); audio.conversionFailures = 0;
        active.exitCodeValid = true;
        check("known exited DSP cannot claim a live healthy capture cleanup opportunity", !eligible());
    }
    d.capturePhase = d.renderPhase = WasapiBackend::Phase::active; d.clock.status = aura::ClockBridge::Status::running;
    d.clock.renderedFrames = 256;
    check("active streams and SRC without processed submission are not running", !SystemRoute::audioIsRunning(d));
    d.submittedDspFrames = 1; check("accepted and committed DSP frames allow running", SystemRoute::audioIsRunning(d));
    d.clock.status = aura::ClockBridge::Status::priming;
    check("priming cannot report running even with old counts", !SystemRoute::audioIsRunning(d));
    d.clock.status = aura::ClockBridge::Status::running; d.captureError = E_FAIL;
    check("capture fault outranks active phases and output counts", !SystemRoute::audioIsRunning(d));
    d.captureError = 0; d.externalFault = E_FAIL;
    check("external fault outranks active phases", !SystemRoute::audioIsRunning(d));
    d.externalFault = 0; d.renderError = E_FAIL;
    check("render fault outranks active phases", !SystemRoute::audioIsRunning(d));
    d.renderError = 0;
    {
        auto duplex=d; duplex.asioCaptureInput=true;
        duplex.clock={}; duplex.asioAcceptedInputFrames=0;
        check("duplex initial discard cannot report running from stale output counts", !SystemRoute::audioIsRunning(duplex));
        duplex.asioAcceptedInputFrames=64;
        check("duplex admitted input and DSP submission require no fabricated SRC clock", SystemRoute::audioIsRunning(duplex));
        duplex.submittedDspFrames=0;
        check("duplex admitted input alone is still priming", !SystemRoute::audioIsRunning(duplex));
        duplex.submittedDspFrames=1; duplex.externalFault=E_FAIL;
        check("duplex external fault remains authoritative", !SystemRoute::audioIsRunning(duplex));
    }
    d.capturePhase = WasapiBackend::Phase::stopped;
    check("ended capture never retains previous running phase with stale error0", SystemRoute::observedAudioPhase(d) != SystemRoute::Phase::running);
    d.capturePhase = WasapiBackend::Phase::active; d.renderPhase = WasapiBackend::Phase::failed;
    check("failed render never retains previous running phase with stale error0", SystemRoute::observedAudioPhase(d) != SystemRoute::Phase::running);
    d.renderPhase = WasapiBackend::Phase::active;
    check("active drain cannot be cut short", !SystemRoute::mayStopBackend(d, 3499, 1000));
    check("stale poll tick cannot underflow newly requested drain", !SystemRoute::mayStopBackend(d, 1000, 1001));
    check("explicit drain budget permits final stop", SystemRoute::mayStopBackend(d, 3500, 1000));
    d.faultDrainCompleted = true; check("confirmed drain permits final stop", SystemRoute::mayStopBackend(d, 1010, 1000));
    d.faultDrainCompleted = false; d.renderPhase = WasapiBackend::Phase::failed;
    check("terminal failed render permits join", SystemRoute::mayStopBackend(d, 1000, 1000));
    {
        WasapiBackend backend;
        backend.requestFault(S_OK); check("positive request is not a fault", backend.diagnostics().externalFault == 0);
        backend.requestFault(E_INVALIDARG); backend.requestFault(E_FAIL); backend.requestDrain(); backend.stop();
        const auto stopped = backend.diagnostics();
        check("first backend fault survives later requests drain and stop", stopped.externalFault == E_INVALIDARG);
        check("offline backend never starts streams", !stopped.captureStarted && !stopped.renderStarted && !stopped.keepAliveStarted && stopped.submittedDspFrames == 0);
    }
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto source = SUCCEEDED(apartment) ? renderEndpoint() : juce::String();
    check("absent playback endpoint is not reported as an identified sink",
        !aura::isYourRackVirtualSink(L"aura-invalid-dac-for-offline-test"));
    const auto installed = aura::queryInstalledIngresses();
    for (const auto& candidate : installed.entries)
    {
        const auto& render = candidate.kind == aura::InstalledIngressKind::vbCable ? candidate.playback : candidate.endpoint;
        if (candidate.kind != aura::InstalledIngressKind::yourRack)
        {
            check("third-party ingress remains distinct from the own silent sink", !aura::isYourRackVirtualSink(render.id));
            continue;
        }
        auto input = root.clone();
        input.getDynamicObject()->setProperty("outputId", juce::String(render.id.c_str()));
        const auto config = directory.getChildFile("input-only-output.json");
        const auto status = directory.getChildFile("input-only-output-status.json");
        const bool saved = config.replaceWithText(juce::JSON::toString(input));
        SystemRoute route;
        check("installed own sink is refused as output before opening the invalid test source or launching DSP",
            saved && !route.start(config, status, exe) && route.terminal()
            && route.status()["reason"].toString() == "input-only-output" && int(route.status()["workerPid"]) == 0
            && !bool(route.status()["captureEverStarted"]) && !bool(route.status()["renderEverStarted"]));
        break;
    }
    // These routes deliberately cannot Initialize/Start: no source, or a valid
    // read-only source and nonexistent DAC. No default endpoint is selected.
    for (int i = 0; i < 2; ++i)
    {
        auto input = root.clone();
        input.getDynamicObject()->setProperty("sourceId", i && source.isNotEmpty() ? source
            : juce::String("{0.0.0.00000000}.{00000000-0000-4000-8000-000000000001}"));
        input.getDynamicObject()->setProperty("outputId", "{0.0.0.00000000}.{00000000-0000-4000-8000-000000000002}");
        const auto config = directory.getChildFile("bad-endpoint-" + juce::String(i) + ".json");
        const auto status = directory.getChildFile("bad-endpoint-" + juce::String(i) + "-status.json");
        config.replaceWithText(juce::JSON::toString(input));
        SystemRoute route;
        check(i ? "valid source bad DAC preflight fails before child or audio" : "missing source preflight fails before child or audio",
            !route.start(config, status, exe) && route.terminal() && route.exitCode() == 1
            && route.status()["reason"].toString() == "endpoint-preflight" && int(route.status()["workerPid"]) == 0
            && !bool(route.status()["captureEverStarted"]) && !bool(route.status()["renderEverStarted"]));
        juce::String error; const auto snapshot = SystemRoute::readStatus(status, error);
        check("terminal status snapshot readable while owner retains file", error.isEmpty() && snapshot["phase"].toString() == "faulted");
        check("owner status retains exact endpoint binding without session state", snapshot["sourceId"] == input["sourceId"]
            && snapshot["outputId"] == input["outputId"] && !snapshot.hasProperty("session"));
        check(i ? "native preflight identifies the unavailable output" : "native preflight identifies the unavailable input",
            (!i || source.isNotEmpty()) && snapshot["preflightUnavailableEndpoint"] == juce::var(i ? "output" : "input")
            && int(snapshot["error"]) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
        const auto initialText = status.loadFileAsString();
        SystemRoute duplicate;
        check("existing status cannot be replaced by a new route", !duplicate.start(config, status, exe) && status.loadFileAsString() == initialText);
        HANDLE overwrite = CreateFileW(status.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        check("owned status denies foreign write access", overwrite == INVALID_HANDLE_VALUE);
        if (overwrite != INVALID_HANDLE_VALUE) CloseHandle(overwrite);
        check("duplicate launch cannot replace route state", !route.start(config, status, exe) && route.status()["reason"].toString() == "endpoint-preflight");
    }
    if (SUCCEEDED(apartment)) CoUninitialize();
    check("readonly active source discovered for bad DAC test", source.isNotEmpty());
    {
        const auto config = directory.getChildFile("invalid-type.json"); bad = root.clone();
        bad.getDynamicObject()->setProperty("sampleRate", "48000"); config.replaceWithText(juce::JSON::toString(bad));
        SystemRoute route;
        check("invalid typed configuration fails before endpoint or process", !route.start(config, directory.getChildFile("invalid-type-status.json"), exe)
            && route.status()["reason"].toString() == "configuration-contract" && int(route.status()["workerPid"]) == 0);
        SystemRoute preserve;
        const auto content = config.loadFileAsString();
        check("status config collision preserves config", !preserve.start(config, config, exe) && config.loadFileAsString() == content);
    }
    const auto eventName = aura::transport::WorkerProcess::uniqueLocalName(L"AuraRouteStop");
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
    const auto stopFile = directory.getChildFile("stop-status.json");
    auto stop = stopStatus(eventName); stopFile.replaceWithText(juce::JSON::toString(stop)); juce::String error;
    check("cooperative stop verifies live owner creation executable and event", event && SystemRoute::signalStop(stopFile, exe, error)
        && WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
    const auto executableAlias = directory.getChildFile("stop-owner-alias.exe");
    const auto executableCopy = directory.getChildFile("stop-owner-copy.exe");
    check("setup system stop executable identity aliases", CreateHardLinkW(executableAlias.getFullPathName().toWideCharPointer(),
        exe.getFullPathName().toWideCharPointer(), nullptr) && exe.copyFileTo(executableCopy));
    ResetEvent(event);
    check("system stop rejects identical executable copy", !SystemRoute::signalStop(stopFile, executableCopy, error)
        && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    check("system stop accepts same executable file via alias", SystemRoute::signalStop(stopFile, executableAlias, error)
        && WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
    for (int i = 0; i < 6; ++i)
    {
        ResetEvent(event); auto rejected = stop.clone();
        if (i == 0) rejected.getDynamicObject()->setProperty("ownerCreated", "1");
        if (i == 1) rejected.getDynamicObject()->setProperty("terminal", true);
        if (i == 2) rejected.getDynamicObject()->setProperty("stopEvent", "Local\\Other-Event");
        if (i == 3) rejected.getDynamicObject()->setProperty("ownerPid", juce::int64(0));
        if (i == 4) rejected.getDynamicObject()->setProperty("stopEvent", "Local\\AuraRouteStop-" + juce::String(GetCurrentProcessId()) + "-" + juce::String::repeatedString("z", 38));
        if (i == 5) rejected.getDynamicObject()->setProperty("stopEvent", "Local\\AuraRouteStop-" + juce::String(GetCurrentProcessId()) + "-{00000000-0000-0000-0000-000000000000}");
        stopFile.replaceWithText(juce::JSON::toString(rejected));
        check("reject stale or malformed stop identity without signaling", !SystemRoute::signalStop(stopFile, exe, error) && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    }
    stopFile.replaceWithText(juce::JSON::toString(stop)); ResetEvent(event);
    check("reject different executable owner", !SystemRoute::signalStop(stopFile, directory.getChildFile("other.exe"), error) && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    {
        HANDLE file = CreateFileW(stopFile.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        OVERLAPPED overlap{};
        const bool locked = file != INVALID_HANDLE_VALUE && LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap);
        SystemRoute::readStatus(stopFile, error);
        check("exclusive status rewrite prevents partial read", locked && error == "Status file busy; retry.");
        if (locked) UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        SystemRoute::readStatus(stopFile, error); check("released status lock allows coherent read", error.isEmpty());
    }
    if (event) CloseHandle(event);
    int failed = 0; juce::Array<juce::var> cases;
    for (auto& r : results)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", r.name); item->setProperty("passed", r.passed);
        cases.add(juce::var(item)); failed += !r.passed;
    }
    auto* summary = new juce::DynamicObject(); summary->setProperty("count", int(results.size())); summary->setProperty("failed", failed);
    summary->setProperty("cases", juce::var(cases)); summary->setProperty("audioStreamsStarted", false);
    const bool written = output.replaceWithText(juce::JSON::toString(juce::var(summary)));
    std::cout << results.size() << " checks, " << failed << " failed\n";
    return failed || !written ? 1 : 0;
}
