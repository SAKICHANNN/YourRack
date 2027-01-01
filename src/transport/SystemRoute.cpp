#include "SystemRoute.h"
#include "InstalledIngress.h"
#include "SilentPrefillRequest.h"
#include "SharedStreamEffects.h"
#include "ReprepareSnapshot.h"
#include "OwnedExecutableIdentity.h"
#include "PcmCodec.h"
#include <objbase.h>
#include <array>
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
#include "../../tests/SystemRouteRenderedCapture.h"
#endif

namespace aura
{
juce::String asioSystemEntrySourceMode(const juce::var& value) noexcept
{
    if (value.getDynamicObject() == nullptr) return {};
    if (!value.hasProperty("sourceMode")) return "capture"; // Existing eight-field capture records.
    const auto mode = value["sourceMode"];
    return mode.isString() && (mode == juce::var("capture") || mode == juce::var("loopback") || mode == juce::var("asio-input"))
        ? mode.toString() : juce::String{};
}
bool validAsioSystemEntry(const juce::var& value) noexcept
{
    const auto mode = asioSystemEntrySourceMode(value);
    const bool nativeInput = mode == "asio-input";
    if (mode.isEmpty() || value.getDynamicObject()->getProperties().size() != (nativeInput ? 11 : value.hasProperty("sourceMode") ? 9 : 8)) return false;
    const auto text = [&](const char* key, int maximum)
    {
        const auto& v = value[key]; if (!v.isString() || v.toString().isEmpty() || v.toString().length() > maximum) return false;
        for (const auto c : v.toString()) if (c < 32) return false;
        return true;
    };
    const auto number = [&](const char* key, int minimum, int maximum)
    { const auto& v = value[key]; return (v.isInt() || v.isInt64()) && juce::int64(v) >= minimum && juce::int64(v) <= maximum; };
    if (!text("captureId", 1024) || !text("targetRenderId", 1024) || !text("fallbackRenderId", 1024)
        || !text("asioDriverId", 38) || value["asioDriverId"].toString().length() != 38
        || !number("asioLeftChannel", 0, 4095) || !number("asioRightChannel", 0, 4095)
        || int(value["asioLeftChannel"]) == int(value["asioRightChannel"])
        || !number("sampleRate", 8000, 384000) || !supportedAudioSampleRate(uint32_t(int(value["sampleRate"])))
        || !number("periodFrames", 1, 8192)
        || (nativeInput && (!number("asioInputLeftChannel", 0, 4095) || !number("asioInputRightChannel", 0, 4095)
            || int(value["asioInputLeftChannel"]) == int(value["asioInputRightChannel"])))) return false;
    CLSID driver{};
    const auto driverText = value["asioDriverId"].toString();
    if (!driverText.startsWithChar('{') || !driverText.endsWithChar('}')
        || FAILED(CLSIDFromString(driverText.toWideCharPointer(), &driver)) || IsEqualGUID(driver, GUID_NULL)) return false;
    for (const auto* key : {"captureId", "targetRenderId", "fallbackRenderId"})
    {
        const auto id = value[key].toString(); CLSID wrongNamespace{};
        if (id.length() == 38 && id.startsWithChar('{') && id.endsWithChar('}')
            && SUCCEEDED(CLSIDFromString(id.toWideCharPointer(), &wrongNamespace))) return false;
    }
    const auto capture = value["captureId"].toString(), target = value["targetRenderId"].toString(), fallback = value["fallbackRenderId"].toString();
    return (mode == "loopback" || nativeInput ? capture.equalsIgnoreCase(target) : !capture.equalsIgnoreCase(target))
        && !capture.equalsIgnoreCase(fallback) && !target.equalsIgnoreCase(fallback)
        && !capture.equalsIgnoreCase(value["asioDriverId"].toString()) && !target.equalsIgnoreCase(value["asioDriverId"].toString())
        && !fallback.equalsIgnoreCase(value["asioDriverId"].toString());
}
juce::String asioSystemEntryLeaseMode(const juce::var& value) noexcept
{
    if (!validAsioSystemEntry(value)) return {};
    const auto mode = asioSystemEntrySourceMode(value);
    return mode == "asio-input" ? juce::String("loopback") : mode;
}
bool sameAsioSystemEntry(const juce::var& a, const juce::var& b) noexcept
{
    if (!validAsioSystemEntry(a) || !validAsioSystemEntry(b)) return false;
    if (asioSystemEntrySourceMode(a) != asioSystemEntrySourceMode(b)) return false;
    for (const auto* key : {"captureId", "targetRenderId", "fallbackRenderId", "asioDriverId"})
        if (!a[key].toString().equalsIgnoreCase(b[key].toString())) return false;
    for (const auto* key : {"asioLeftChannel", "asioRightChannel", "sampleRate", "periodFrames"})
        if (juce::int64(a[key]) != juce::int64(b[key])) return false;
    if (asioSystemEntrySourceMode(a) == "asio-input")
        for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel"})
            if (juce::int64(a[key]) != juce::int64(b[key])) return false;
    return true;
}
namespace
{
constexpr DWORD statusLimit = 65536;
bool integer(const juce::var& v, int64_t minimum, int64_t maximum)
{ return (v.isInt() || v.isInt64()) && static_cast<juce::int64>(v) >= minimum && static_cast<juce::int64>(v) <= maximum; }
bool text(const juce::var& v, int maximum)
{
    if (!v.isString()) return false;
    const auto s = v.toString();
    if (s.isEmpty() || s.length() > maximum) return false;
    for (auto c : s) if (c < 32) return false;
    return true;
}
uint64_t creationTime(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
const char* phaseName(SystemRoute::Phase p)
{
    switch (p)
    {
    case SystemRoute::Phase::idle: return "idle";
    case SystemRoute::Phase::validating: return "validating";
    case SystemRoute::Phase::workerStarting: return "worker-starting";
    case SystemRoute::Phase::audioStarting: return "audio-starting";
    case SystemRoute::Phase::priming: return "priming";
    case SystemRoute::Phase::running: return "running";
    case SystemRoute::Phase::draining: return "draining";
    case SystemRoute::Phase::stopping: return "stopping";
    case SystemRoute::Phase::stopped: return "stopped";
    case SystemRoute::Phase::faulted: return "faulted";
    }
    return "unknown";
}
// Native locks make a single owned file coherent without replacing a path
// while another writer or unrelated file could occupy it. No callback I/O.
struct FileLock
{
    HANDLE file; OVERLAPPED overlap{}; bool locked;
    FileLock(HANDLE f, bool exclusive) : file(f), locked(LockFileEx(f,
        LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, MAXDWORD, MAXDWORD, &overlap) != FALSE) {}
    ~FileLock() { if (locked) UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap); }
};
struct OwnedHandle
{
    HANDLE h;
    ~OwnedHandle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
}
SystemRoute::SystemRoute() = default;
SystemRoute::~SystemRoute()
{
    phase = Phase::stopping;
    if (backend) backend->stop();
    backend.reset();
    worker.stop(); // Mapping remains live throughout every backend callback.
    alternate.stop();
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
    if (renderedCapture)
    {
        try { renderedCapture->finish(status()); }
        catch (...) { renderedCapture->unavailable(ERROR_NOT_ENOUGH_MEMORY); renderedCapture->finish({}); }
    }
#endif
    if (stopEvent) CloseHandle(stopEvent);
    if (entryEvent) CloseHandle(entryEvent);
    if (streamAdmission) CloseHandle(streamAdmission);
    if (statusHandle != INVALID_HANDLE_VALUE) CloseHandle(statusHandle);
}
juce::String SystemRoute::parseConfiguration(const juce::var& root, Configuration& result)
{
    if (root.getDynamicObject() == nullptr) return "Configuration must be an object.";
    const juce::StringArray keys{"schema", "sourceId", "sourceMode", "stereoDownmix", "exclusiveInput", "inputPcm24In32", "inputSampleRate", "inputPeriodFrames", "outputId", "outputMode", "outputFormat", "sampleRate", "periodFrames", "workerQuanta", "prefillFrames", "integerDither", "session", "runSeconds", "timingTraceSeconds", "retainStartupReserve", "experimentalClockRate", "highQualitySrc", "entryGate", "outputBackend", "asioDriverId", "asioLeftChannel", "asioRightChannel", "asioInputLeftChannel", "asioInputRightChannel", "asioSystemEntry", "asioRecoveryGuard"};
    for (const auto& property : root.getDynamicObject()->getProperties())
        if (!keys.contains(property.name.toString())) return "Unknown configuration property.";
    const bool asio = root.hasProperty("outputBackend") && root["outputBackend"].isString()
        && root["outputBackend"].toString() == "asio";
    const bool asioInput = root["sourceMode"].isString() && root["sourceMode"].toString() == "asio-input";
    if ((!asioInput && (root.hasProperty("asioInputLeftChannel") || root.hasProperty("asioInputRightChannel")))
        || (asioInput && (!asio || !integer(root["asioInputLeftChannel"], 0, 4095)
            || !integer(root["asioInputRightChannel"], 0, 4095)
            || int(root["asioInputLeftChannel"]) == int(root["asioInputRightChannel"]))))
        return "ASIO input channels require an explicit same-provider ASIO input route and a distinct stereo pair.";
    if ((root.hasProperty("outputBackend") && (!root["outputBackend"].isString()
            || (root["outputBackend"].toString() != "asio" && root["outputBackend"].toString() != "wasapi")))
        || (asio && (!root["outputId"].isString() || root["outputId"].toString().isNotEmpty()
            || !text(root["asioDriverId"], 38) || root["asioDriverId"].toString().length() != 38
            || !integer(root["asioLeftChannel"], 0, 4095) || !integer(root["asioRightChannel"], 0, 4095)
            || int(root["asioLeftChannel"]) == int(root["asioRightChannel"]))))
        return "Invalid output backend identity or ASIO stereo channel pair.";
    if (!asio && (root.hasProperty("asioDriverId") || root.hasProperty("asioLeftChannel") || root.hasProperty("asioRightChannel")))
        return "ASIO driver fields require the ASIO output backend.";
    if (!integer(root["schema"], 1, 1)
        || (asioInput ? !root["sourceId"].isString() || root["sourceId"].toString().isNotEmpty() : !text(root["sourceId"], 1024))
        || (!asio && !text(root["outputId"], 1024))
        || !root["outputMode"].isString() || (root["outputMode"].toString() != "shared" && root["outputMode"].toString() != "exclusive" && root["outputMode"].toString() != "shared-raw")
        || !integer(root["sampleRate"], audioSampleRates.front(), audioSampleRates.back())
        || !transport::supportedSampleRate(static_cast<uint32_t>(static_cast<int>(root["sampleRate"])))
        || !integer(root["periodFrames"], 1, 8192)
        || !integer(root["workerQuanta"], 1, transport::capacity / 2 - 1)
        || !(asioInput ? integer(root["prefillFrames"], 0, 0) : integer(root["prefillFrames"], 512, 131072))
        || !root["integerDither"].isBool() || !text(root["session"], 32700) || !integer(root["runSeconds"], 0, 86400)
        || (root.hasProperty("retainStartupReserve") && !root["retainStartupReserve"].isBool())
        || (root.hasProperty("experimentalClockRate") && !root["experimentalClockRate"].isBool())
        || (root.hasProperty("highQualitySrc") && !root["highQualitySrc"].isBool())
        || (root.hasProperty("entryGate") && !root["entryGate"].isBool())
        || (root.hasProperty("stereoDownmix") && !root["stereoDownmix"].isBool())
        || (root.hasProperty("exclusiveInput") && !root["exclusiveInput"].isBool())
        || (root.hasProperty("inputPcm24In32") && !root["inputPcm24In32"].isBool())
        || (root.hasProperty("inputSampleRate") && !integer(root["inputSampleRate"], 0, audioSampleRates.back()))
        || (root.hasProperty("inputPeriodFrames") && !integer(root["inputPeriodFrames"], 0, 8192))
        || (root.hasProperty("timingTraceSeconds") && !integer(root["timingTraceSeconds"], 0, 128))
        || (root.hasProperty("sourceMode") && (!root["sourceMode"].isString()
            || (root["sourceMode"].toString() != "loopback" && root["sourceMode"].toString() != "capture" && !asioInput))))
        return "Invalid/missing configuration type, range or unsupported rate.";
    if (asioInput && (bool(root["exclusiveInput"]) || bool(root["stereoDownmix"]) || bool(root["inputPcm24In32"])
        || int(root["inputSampleRate"]) != 0 || int(root["inputPeriodFrames"]) != 0
        || root.hasProperty("asioRecoveryGuard")
        || int(root["timingTraceSeconds"]) != 0
        || (uint32_t(int(root["periodFrames"])) + transport::frames - 1) / transport::frames > uint32_t(int(root["workerQuanta"]))))
        return "Same-provider ASIO input requires native capture, no Windows clock options, and reserve for the complete native burst.";
    if (!juce::File::isAbsolutePath(root["session"].toString())) return "Session must have an absolute path.";
    Configuration candidate;
    if (root.hasProperty("asioRecoveryGuard"))
    {
        const auto guard = root["asioRecoveryGuard"];
        if (!asio || root.hasProperty("asioSystemEntry") || bool(root["entryGate"]) || guard.getDynamicObject() == nullptr)
            return "ASIO recovery guard requires a manual, ungated ASIO route.";
        const juce::StringArray fields{"minFrames", "maxFrames", "preferredFrames", "granularity", "nativeType"};
        if (guard.getDynamicObject()->getProperties().size() != fields.size()) return "Incomplete ASIO recovery guard.";
        for (const auto& property : guard.getDynamicObject()->getProperties())
            if (!fields.contains(property.name.toString())) return "Unknown ASIO recovery guard field.";
        for (const auto* key : {"minFrames", "maxFrames", "preferredFrames", "granularity", "nativeType"})
            if (!integer(guard[key], juce::String(key) == "granularity" ? -1 : 0, INT32_MAX)) return "Invalid ASIO recovery guard type or range.";
        auto& value = candidate.audio.asioRecoveryGuard;
        value.enabled = true; value.minFrames = uint32_t(int(guard["minFrames"])); value.maxFrames = uint32_t(int(guard["maxFrames"]));
        value.preferredFrames = uint32_t(int(guard["preferredFrames"])); value.granularity = int(guard["granularity"]); value.nativeType = int(guard["nativeType"]);
        if (!value.valid()) return "Invalid ASIO recovery guard geometry or native format.";
    }
    if (root.hasProperty("asioSystemEntry"))
    {
        const auto binding = root["asioSystemEntry"];
        if (!asio || !validAsioSystemEntry(binding) || !root["entryGate"].isBool() || !bool(root["entryGate"])
            || asioSystemEntrySourceMode(binding) != root["sourceMode"].toString()
            || (!asioInput && !binding["captureId"].toString().equalsIgnoreCase(root["sourceId"].toString())))
            return "ASIO system entry needs an exact explicit source mode/MM pairing and staged grant.";
        for (const auto* key : {"asioDriverId", "asioLeftChannel", "asioRightChannel", "sampleRate", "periodFrames"})
            if (binding[key] != root[key]) return "ASIO system entry does not match the selected native output tuple.";
        if (asioInput)
            for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel"})
                if (binding[key] != root[key]) return "ASIO system entry does not match the selected native input tuple.";
        candidate.asioSystemEntry = binding.clone();
        candidate.audio.systemTargetRenderId = binding["targetRenderId"].toString().toWideCharPointer();
        candidate.audio.systemFallbackRenderId = binding["fallbackRenderId"].toString().toWideCharPointer();
    }
    if (asio)
    {
        candidate.audio.outputBackend = WasapiBackend::OutputBackend::asio;
        candidate.audio.asioDriverId = root["asioDriverId"].toString().toWideCharPointer();
        CLSID clsid{};
        if ((asioInput && (candidate.audio.asioDriverId.front() != L'{' || candidate.audio.asioDriverId.back() != L'}'))
            || FAILED(CLSIDFromString(candidate.audio.asioDriverId.c_str(), &clsid))
            || (asioInput && IsEqualGUID(clsid, GUID_NULL))) return "Invalid ASIO class ID.";
        candidate.audio.asioLeftChannel = uint32_t(int(root["asioLeftChannel"]));
        candidate.audio.asioRightChannel = uint32_t(int(root["asioRightChannel"]));
        candidate.audio.asioCaptureInput = asioInput;
        if (asioInput)
        {
            candidate.audio.asioInputLeftChannel = uint32_t(int(root["asioInputLeftChannel"]));
            candidate.audio.asioInputRightChannel = uint32_t(int(root["asioInputRightChannel"]));
        }
    }
    if (root.hasProperty("outputFormat"))
    {
        if (!root["outputFormat"].isString()) return "Output format must be a recognized exact format token.";
        const auto token = root["outputFormat"].toString().toStdString();
        if (!parseOutputSampleFormatToken(token, candidate.audio.outputFormat))
            return "Output format must be a recognized exact format token.";
    }
    candidate.audio.captureId = root["sourceId"].toString().toWideCharPointer();
    candidate.audio.renderId = root["outputId"].toString().toWideCharPointer();
    if (!asioInput && _wcsicmp(candidate.audio.captureId.c_str(), candidate.audio.renderId.c_str()) == 0) return "Source and final output must differ.";
    // Legacy configurations retain their render-loopback route. Direct capture
    // requires an explicit recording endpoint ID; preflight checks its flow.
    // Never substitute a default recording endpoint or infer a virtual device
    // from its friendly name.
    candidate.audio.loopback = !root.hasProperty("sourceMode") || root["sourceMode"].toString() == "loopback";
    if (asio && !root["sourceMode"].isString()) return "ASIO requires an explicit capture, loopback or same-provider ASIO input source mode.";
    candidate.audio.loopbackKeepAlive = candidate.audio.loopback;
    candidate.audio.stereoDownmix = root.hasProperty("stereoDownmix") && bool(root["stereoDownmix"]);
    candidate.audio.exclusiveInput = root.hasProperty("exclusiveInput") && bool(root["exclusiveInput"]);
    candidate.audio.inputPcm24In32 = root.hasProperty("inputPcm24In32") && bool(root["inputPcm24In32"]);
    candidate.audio.inputSampleRate = root.hasProperty("inputSampleRate") ? uint32_t(int(root["inputSampleRate"])) : 0;
    candidate.audio.inputPeriodFrames = root.hasProperty("inputPeriodFrames")
        ? uint32_t(int(root["inputPeriodFrames"])) : 0;
    if ((candidate.audio.exclusiveInput && (candidate.audio.loopback || candidate.audio.stereoDownmix))
        || (candidate.audio.inputPcm24In32 && (!candidate.audio.exclusiveInput || candidate.audio.loopback))
        || (candidate.audio.inputSampleRate && (!candidate.audio.exclusiveInput || candidate.audio.loopback
            || !transport::supportedSampleRate(candidate.audio.inputSampleRate)))
        || (!candidate.audio.exclusiveInput && candidate.audio.inputPeriodFrames))
        return "Exclusive PCM24 input requires capture; input representation, sample rate and period require exclusive input and a supported rate.";
    candidate.audio.exclusiveOutput = root["outputMode"].toString() == "exclusive";
    candidate.audio.rawOutput = root["outputMode"].toString() == "shared-raw";
    candidate.entryGated = root.hasProperty("entryGate") && bool(root["entryGate"]);
    if (candidate.entryGated && ((!asio && !candidate.audio.exclusiveOutput)
        || candidate.audio.rawOutput || (asio && candidate.asioSystemEntry.isVoid())))
        return "Entry gate requires exclusive WASAPI output or an explicit typed ASIO system pairing.";
    candidate.audio.outputRate = static_cast<uint32_t>(static_cast<int>(root["sampleRate"]));
    candidate.audio.outputPeriodFrames = static_cast<uint32_t>(static_cast<int>(root["periodFrames"]));
    candidate.audio.workerQuanta = static_cast<uint32_t>(static_cast<int>(root["workerQuanta"]));
    candidate.audio.targetInputFrames = static_cast<uint32_t>(static_cast<int>(root["prefillFrames"]));
    candidate.audio.integerDither = static_cast<bool>(root["integerDither"]);
    candidate.audio.retainStartupReserve = root.hasProperty("retainStartupReserve") && bool(root["retainStartupReserve"]);
    candidate.audio.experimentalClockRate = root.hasProperty("experimentalClockRate") && bool(root["experimentalClockRate"]);
    candidate.audio.highQualitySrc = root.hasProperty("highQualitySrc") && bool(root["highQualitySrc"]);
    if (asio && (candidate.audio.exclusiveOutput || candidate.audio.rawOutput
        || candidate.audio.outputFormat != OutputSampleFormat::automatic || candidate.audio.highQualitySrc
        || candidate.audio.experimentalClockRate || candidate.audio.retainStartupReserve))
        return "ASIO requires native output format and shared mode token; experimental/HQ clock modes are unavailable.";
    if (candidate.audio.highQualitySrc && candidate.audio.targetInputFrames > 65536)
        return "High quality SRC raw prefill exceeds the supported 65536-frame budget.";
    if (candidate.audio.highQualitySrc && (candidate.audio.retainStartupReserve || candidate.audio.experimentalClockRate))
        return "High quality SRC cannot combine with experimental clock or startup reserve modes.";
    if (root.hasProperty("timingTraceSeconds"))
        candidate.audio.timingTraceSeconds = static_cast<uint32_t>(static_cast<int>(root["timingTraceSeconds"]));
    candidate.session = juce::File(root["session"].toString());
    candidate.runSeconds = static_cast<uint32_t>(static_cast<int>(root["runSeconds"]));
    result = std::move(candidate); return {};
}
bool SystemRoute::audioIsRunning(const WasapiBackend::Diagnostics& d) noexcept
{
    return d.capturePhase == WasapiBackend::Phase::active && d.renderPhase == WasapiBackend::Phase::active
        && !FAILED(d.captureError) && !FAILED(d.renderError) && !FAILED(d.externalFault)
        && (d.asioCaptureInput ? d.asioAcceptedInputFrames>0
            : d.clock.status == ClockBridge::Status::running && d.clock.renderedFrames > 0)
        && d.submittedDspFrames > 0;
}
SystemRoute::Phase SystemRoute::observedAudioPhase(const WasapiBackend::Diagnostics& d) noexcept
{
    if (audioIsRunning(d)) return Phase::running;
    return d.capturePhase == WasapiBackend::Phase::active && d.renderPhase == WasapiBackend::Phase::active
        ? Phase::priming : Phase::audioStarting;
}
bool SystemRoute::mayStopBackend(const WasapiBackend::Diagnostics& d, uint64_t now, uint64_t beginning) noexcept
{
    return d.renderPhase == WasapiBackend::Phase::failed || d.renderPhase == WasapiBackend::Phase::stopped
        || d.faultDrainCompleted || (now >= beginning && now - beginning >= 2500);
}
void SystemRoute::latch(int32_t code, const char* reason)
{
    if (!errorCode) { errorCode = FAILED(code) ? code : E_FAIL; errorReason = reason; }
}
static int64_t routeTimingTick() noexcept
{
    LARGE_INTEGER tick{};
    return QueryPerformanceCounter(&tick) ? tick.QuadPart : 0;
}

static const char* prohibitedOutput(const WasapiBackend::Config& audio)
{
    if (audio.outputBackend != WasapiBackend::OutputBackend::wasapi) return nullptr;
    if (isYourRackVirtualSink(audio.renderId)) return "input-only-output";
    if (!audio.loopback && installedCablePlaybackFeedsCapture(audio.captureId, audio.renderId))
        return "cable-feedback-output";
    return nullptr;
}

bool SystemRoute::start(const juce::File& configFile, const juce::File& statusFile, const juce::File& exe,
                        const juce::String& streamAdmissionEventName)
{
    if (phase != Phase::idle) return false;
    phase = Phase::validating; ownerCreated = creationTime(GetCurrentProcess()); started = GetTickCount64();
    if (statusFile == configFile || !statusFile.getParentDirectory().isDirectory())
    { latch(E_INVALIDARG, "status-path"); phase = Phase::faulted; return false; }
    statusHandle = CreateFileW(statusFile.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (statusHandle == INVALID_HANDLE_VALUE)
    { statusError = GetLastError(); latch(HRESULT_FROM_WIN32(statusError), "status-create"); phase = Phase::faulted; return false; }
    auto fail = [&](int32_t code, const char* reason) { latch(code, reason); finish(); return false; };
    if (!ownerCreated) return fail(HRESULT_FROM_WIN32(GetLastError()), "owner-identity");
    if (!configFile.existsAsFile() || configFile.getSize() == 0 || configFile.getSize() > statusLimit)
        return fail(E_INVALIDARG, "configuration-file");
    juce::var root;
    if (juce::JSON::parse(configFile.loadFileAsString(), root).failed()) return fail(E_INVALIDARG, "configuration-json");
    const auto invalid = parseConfiguration(root, configuration);
    if (invalid.isNotEmpty()) return fail(E_INVALIDARG, "configuration-contract");
    if (streamAdmissionEventName.isNotEmpty())
    {
        if (configuration.entryGated || configuration.audio.outputBackend != WasapiBackend::OutputBackend::wasapi
            || !configuration.audio.exclusiveOutput || !streamAdmissionEventName.startsWith("Local\\AuraCutover-")
            || streamAdmissionEventName.length() > 128)
            return fail(E_INVALIDARG, "stream-admission-contract");
        streamAdmission = OpenEventW(SYNCHRONIZE, FALSE, streamAdmissionEventName.toWideCharPointer());
        if (!streamAdmission) return fail(HRESULT_FROM_WIN32(GetLastError()), "stream-admission-open");
    }
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
    DWORD armError = ERROR_SUCCESS;
    const bool armCapture = test::SystemRouteRenderedCapture::requested(armError);
    if (armError) return fail(HRESULT_FROM_WIN32(armError), "diagnostic-arm");
    if (armCapture)
    {
        DWORD prepared = ERROR_SUCCESS;
        try
        {
            renderedCapture = std::make_unique<test::SystemRouteRenderedCapture>();
            prepared = renderedCapture->prepare(configuration, statusFile);
        }
        catch (...) { return fail(E_OUTOFMEMORY, "diagnostic-allocation"); }
        if (prepared) return fail(HRESULT_FROM_WIN32(prepared), "diagnostic-preparation");
    }
#endif
    if (configuration.session == statusFile || !configuration.session.existsAsFile() || configuration.session.getSize() == 0
        || configuration.session.getSize() > 32 * 1024 * 1024 || !exe.existsAsFile())
        return fail(E_INVALIDARG, "session-or-executable");
    if (configuration.audio.highQualitySrc && !WasapiBackend::highQualityOutputAvailable(configuration.audio.outputRate))
        return fail(AUDCLNT_E_UNSUPPORTED_FORMAT, "high-quality-output-rate");
    if (const auto* reason = prohibitedOutput(configuration.audio))
        return fail(E_INVALIDARG, reason);
    if (!streamAdmission)
    {
        const auto preflight = validateAudioEndpoints();
        if (FAILED(preflight)) return fail(preflight, "endpoint-preflight");
    }
    stopName = transport::WorkerProcess::uniqueLocalName(L"AuraRouteStop");
    if (stopName.empty()) return fail(E_FAIL, "stop-event-name");
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, stopName.c_str());
    if (!stopEvent || GetLastError() == ERROR_ALREADY_EXISTS) return fail(E_FAIL, "stop-event-create");
    if (configuration.entryGated)
    {
        entryName = transport::WorkerProcess::uniqueLocalName(L"AuraRouteEntry");
        if (entryName.empty()) return fail(E_FAIL, "entry-event-name");
        entryEvent = CreateEventW(nullptr, TRUE, FALSE, entryName.c_str());
        if (!entryEvent || GetLastError() == ERROR_ALREADY_EXISTS) return fail(E_FAIL, "entry-event-create");
        configuration.audio.entryGate = entryEvent;
    }
    sessionSnapshot = statusFile.getSiblingFile("worker-session.aura");
    routeDirectory = statusFile.getParentDirectory(); ownExecutable = exe;
    diagnosticDirectory.select(routeDirectory);
    if (sessionSnapshot == configFile || sessionSnapshot == statusFile || sessionSnapshot == configuration.session || sessionSnapshot.exists())
        return fail(E_INVALIDARG, "snapshot-destination");
    if (configuration.audio.timingTraceSeconds) workerLaunchQpc = routeTimingTick();
    if (!worker.launch(exe.getFullPathName().toWideCharPointer(), configuration.session.getFullPathName().toWideCharPointer(),
        transport::WorkerProcess::Kind::graph, 10000, sessionSnapshot.getFullPathName().toWideCharPointer(), configuration.audio.outputRate))
        return fail(HRESULT_FROM_WIN32(worker.snapshot().winError), "worker-launch");
    process = worker.snapshot(); phase = Phase::workerStarting;
    if (!streamAdmission && WasapiBackend::canPrepareBeforeWorker(configuration.audio))
    {
        auto preparingBackend = std::make_unique<WasapiBackend>();
        if (preparingBackend->start(configuration.audio, *worker.channel(), worker.inputReadyEvent(), WasapiBackend::WorkerStartup::preparing))
            backend = std::move(preparingBackend);
    }
    if (!publish()) { beginDrain(HRESULT_FROM_WIN32(statusError), "status-write"); return false; }
    return true;
}
int32_t SystemRoute::validateAudioEndpoints()
{
    WasapiBackend::Config canonical;
    const auto result = WasapiBackend::validateRoute(configuration.audio, canonical, &preflightUnavailableEndpoint);
    if (SUCCEEDED(result)) configuration.audio = std::move(canonical);
    return result;
}

void SystemRoute::beginDrain(int32_t code, const char* reason)
{
    if (FAILED(code)) latch(code, reason);
    if (phase == Phase::draining)
    { if (backend && errorCode) backend->requestFault(errorCode); return; }
    if (terminal()) return;
    normalStop = !errorCode; drainStart = GetTickCount64(); phase = Phase::draining;
    if (!backend) { finish(); return; }
    if (errorCode) backend->requestFault(errorCode);
    else backend->requestDrain();
}
void SystemRoute::finish()
{
    if (phase == Phase::stopping) return;
    phase = Phase::stopping;
    // A control-plane can observe this before a driver blocks stop/join.
    if (!publish() && statusError) latch(HRESULT_FROM_WIN32(statusError), "status-write");
    std::unique_ptr<WasapiBackend> stoppedDiagnostics;
    uint32_t diagnosticPrimaryPid = 0, diagnosticAlternatePid = 0;
    if (backend)
    {
        backend->stop();
        if (configuration.audio.timingTraceSeconds) backendReleasedQpc = routeTimingTick();
        backendStopCompleted = true; audio = backend->diagnostics();
        syncSharedModeResult();
        if (sharedModeResult == E_PENDING)
            sharedModeResult = errorReason == "shared-mode-timeout" ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : E_ABORT;
        syncGraphSelection(); // Final selected owner is stable after render join.
        if (FAILED(audio.captureError)) latch(audio.captureError, "capture-fault");
        // E_ABORT before render Start is expected on explicit startup cancellation.
        if (FAILED(audio.renderError) && !(normalStop && !audio.renderStarted && audio.renderError == E_ABORT))
            latch(audio.renderError, "render-fault");
        if (backend->deadlineTimingEnabled())
        {
            submissionCadence = backend->submissionCadence();
            inputQueueTiming = backend->inputQueueTiming();
            diagnosticPrimaryPid = activeWorker().snapshot().processId;
            diagnosticAlternatePid = otherWorker().snapshot().processId;
        }
        // The audio threads and clients have stopped. Retain only the
        // backend's joined diagnostic state until the worker has saved the
        // session, so optional exports do not compete with the snapshot.
        if (configuration.audio.timingTraceSeconds || backend->deadlineTimingEnabled())
            stoppedDiagnostics = std::move(backend);
        backend.reset();
        // Clients and audio threads are released. Publish this existing
        // boundary before plugin cleanup so default-output handback can proceed.
        if (!publish() && statusError) latch(HRESULT_FROM_WIN32(statusError), "status-write");
    }
    // Audio clients have already stopped and been released. A normal stop may
    // still need to unload the editor, plugin and platform GUI resources; the
    // audio callback deadline is not a deadline for that process teardown.
    // A reported plugin configuration change is also a controlled teardown:
    // preserve its fault and require the stopped receipt/native exit below,
    // but give state capture and GUI/plugin unload the normal cleanup budget.
    // A rejected capture gap did not fail the healthy DSP worker. After audio
    // release its state/GUI teardown gets the same normal opportunity, without
    // promoting the route fault or bypassing any final snapshot/exit barrier.
    // A cancelled entry gate can already own a fully prepared plugin graph.
    // Allow that healthy worker the same unload time after the backend joins.
    // Unprepared workers, independent faults, and overlapping owners keep the short budget.
    const auto activeCleanup = activeWorker().poll();
    const auto& otherCleanup = otherWorker().snapshot();
    const bool warmedBehindEntry = configuration.entryGated && !audio.captureStarted && !audio.renderStarted
        && activeCleanup.phase == transport::WorkerProcess::Phase::ready && !activeCleanup.winError;
    const bool normalSingleOwnerCleanup = normalStop && (everRunning || warmedBehindEntry) && !errorCode
        && backendStopCompleted && otherCleanup.cleanupComplete;
    const bool reprepareSingleOwnerCleanup = everRunning && backendStopCompleted
        && errorCode == HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED) && errorReason == "worker-fault"
        && !statusError && !drainDeadlineExpired && !graphPending && graphCleanupComplete
        && mayWaitForReprepareCleanup(audio, activeCleanup, otherCleanup);
    const bool captureSingleOwnerCleanup = everRunning && backendStopCompleted
        && errorReason == "capture-fault" && errorCode == audio.captureError
        && !statusError && !drainDeadlineExpired && !graphPending && graphCleanupComplete
        && mayWaitForCaptureFaultCleanup(audio, activeCleanup, otherCleanup);
    const bool cancelledPreparedCutover = streamAdmission && !backend && normalStop
        && activeCleanup.phase == transport::WorkerProcess::Phase::ready && !activeCleanup.winError;
    if (!activeWorker().stop(normalSingleOwnerCleanup || reprepareSingleOwnerCleanup
        || captureSingleOwnerCleanup || cancelledPreparedCutover ? 5000 : 1000))
        latch(E_FAIL, "worker-cleanup");
    if (!stopOtherWorker()) latch(E_FAIL, "other-worker-cleanup");
    if (configuration.audio.timingTraceSeconds) workersReleasedQpc = routeTimingTick();
    process = activeWorker().snapshot();
    if (graphPending)
    {
        graphError = ERROR_CANCELLED; graphPhase = "cancelled";
        graphCleanupComplete = otherWorker().snapshot().cleanupComplete;
        graphPending = false;
    }
    if (process.winError) latch(HRESULT_FROM_WIN32(process.winError), "worker-fault-during-stop");
    else if (process.forced) latch(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "worker-forced-stop");
    else if (process.exitCodeValid && process.exitCode != 0) latch(HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED), "worker-exit-during-stop");
    const bool validSnapshot = process.cleanupComplete && !process.forced && process.exitCodeValid && process.exitCode == 0
        && sessionSnapshot.existsAsFile() && sessionSnapshot.getSize() > 0 && sessionSnapshot.getSize() <= 32 * 1024 * 1024
        && session::shape(juce::JSON::parse(sessionSnapshot));
    sessionSnapshotSaved = !errorCode && validSnapshot;
    sessionSnapshotRecoverable = errorCode && !statusError && !drainDeadlineExpired && graphCleanupComplete
        && mayRecoverSnapshot(errorReason, everRunning, backendStopCompleted, validSnapshot, process, otherWorker().snapshot());
    sessionSnapshotReprepare = errorCode == HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED)
        && !statusError && !drainDeadlineExpired && graphCleanupComplete && !graphPending
        && mayReprepareSnapshot(backendStopCompleted, readReprepareReceipt(sessionSnapshot, process.processId),
            process, otherWorker().snapshot());
    if (!errorCode && process.processId && sessionSnapshot != juce::File() && !sessionSnapshotSaved)
        latch(E_FAIL, "session-snapshot-incomplete");
    if (stoppedDiagnostics)
    {
        const auto directoryError = diagnosticDirectory.error();
        const auto path = diagnosticDirectory.directory().getFullPathName();
        if (configuration.audio.timingTraceSeconds)
        {
            timingTraceExportAttempted = true;
            if (directoryError)
            { timingTrace.requested = true; timingTrace.error = directoryError; }
            else timingTrace = stoppedDiagnostics->exportTimingTrace(path.toWideCharPointer());
        }
        if (stoppedDiagnostics->deadlineTimingEnabled())
        {
            deadlineTimingExportAttempted = true;
            deadlineTimingError = directoryError ? directoryError
                : stoppedDiagnostics->exportDeadlineTiming(path.toWideCharPointer(), diagnosticPrimaryPid, diagnosticAlternatePid);
        }
        stoppedDiagnostics.reset();
    }
    phase = errorCode ? Phase::faulted : Phase::stopped;
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
    if (renderedCapture)
    {
        try { renderedCapture->finish(status()); }
        catch (...) { renderedCapture->unavailable(ERROR_NOT_ENOUGH_MEMORY); renderedCapture->finish({}); }
    }
#endif
    if (!publish(true) && statusError) { latch(HRESULT_FROM_WIN32(statusError), "status-write"); phase = Phase::faulted; }
}
void SystemRoute::observeAudioSnapshot(const WasapiBackend::Diagnostics& snapshot)
{
    audio = snapshot;
    syncSharedModeResult();
    phase = observedAudioPhase(audio);
    if (phase == Phase::running) everRunning = true;
    // A stream can fail after the poll's first diagnostic read. Classify this
    // fresh observation exactly as an earlier fault, retaining the first latch.
    if (FAILED(audio.captureError)) beginDrain(audio.captureError, "capture-fault");
    else if (FAILED(audio.renderError)) beginDrain(audio.renderError, "render-fault");
    else
    {
        const auto ended = [](WasapiBackend::Phase p) { return p == WasapiBackend::Phase::failed || p == WasapiBackend::Phase::stopped; };
        if (ended(audio.capturePhase) || ended(audio.renderPhase)) beginDrain(E_FAIL, "audio-stream-ended");
    }
}
void SystemRoute::poll()
{
    if (polling || terminal() || phase == Phase::idle || phase == Phase::stopping) return;
    const juce::ScopedValueSetter<bool> pollScope(polling, true);
    const auto now = GetTickCount64();
    if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) stopRequested = true;
    if (stopRequested || (configuration.runSeconds != 0
        && now - started >= uint64_t(configuration.runSeconds) * 1000)) beginDrain(S_OK, "requested-stop");
    if (terminal()) return;
    if (backend) audio = backend->diagnostics();
    syncSharedModeResult();
#if defined(AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC)
    if (renderedCapture)
    {
        try { if (renderedCapture->poll(status(), entryEvent, activeWorker())) stopRequested = true; }
        catch (...) { renderedCapture->unavailable(ERROR_NOT_ENOUGH_MEMORY); stopRequested = true; }
    }
#endif
    syncGraphSelection(); // Includes draining/stopping; cannot start a new offer.
    // Observe the render's selected mapping BEFORE deciding which worker death
    // is an active-route fault. No old process is stopped before RT detach.
    pollSilentPrefill(now);
    pollSharedMode(now);
    if (backend && phase == Phase::running && !stopRequested && sharedModeResult != E_PENDING
        && silentPrefillResult != E_PENDING) pollGraph(now);
    process = activeWorker().poll();
    if (process.phase == transport::WorkerProcess::Phase::failed)
        beginDrain(HRESULT_FROM_WIN32(process.winError), "worker-fault");
    if (backend && phase != Phase::workerStarting && FAILED(audio.captureError)) beginDrain(audio.captureError, "capture-fault");
    if (backend && phase != Phase::workerStarting && FAILED(audio.renderError)) beginDrain(audio.renderError, "render-fault");
    if (terminal()) return;
    if (phase == Phase::workerStarting && process.phase == transport::WorkerProcess::Phase::ready)
    {
        if (!workerReadyQpc && configuration.audio.timingTraceSeconds) workerReadyQpc = routeTimingTick();
        if (streamAdmission)
        {
            if (!streamAdmissionDeadline) streamAdmissionDeadline = now + 15000;
            if (now >= streamAdmissionDeadline)
            {
                beginDrain(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "stream-admission-timeout");
                return;
            }
            const auto admitted = WaitForSingleObject(streamAdmission, 0);
            if (admitted == WAIT_TIMEOUT)
            {
                if (now - published >= 250 && !publish()) beginDrain(HRESULT_FROM_WIN32(statusError), "status-write");
                return;
            }
            if (admitted != WAIT_OBJECT_0)
            {
                beginDrain(HRESULT_FROM_WIN32(GetLastError()), "stream-admission-wait");
                return;
            }
            CloseHandle(streamAdmission);
            streamAdmission = nullptr;
            if (const auto* reason = prohibitedOutput(configuration.audio))
            {
                beginDrain(E_INVALIDARG, reason);
                return;
            }
            const auto preflight = validateAudioEndpoints();
            if (FAILED(preflight))
            {
                beginDrain(preflight, "endpoint-preflight");
                return;
            }
        }
        phase = Phase::audioStarting; audioStart = now;
        if (backend)
        {
            if (!backend->completeWorkerPreparation()) beginDrain(E_FAIL, "backend-start");
        }
        else
        {
            backend = std::make_unique<WasapiBackend>();
            if (!backend->start(configuration.audio, *activeWorker().channel(), activeWorker().inputReadyEvent())) beginDrain(E_FAIL, "backend-start");
        }
    }
    if (backend && (phase == Phase::audioStarting || phase == Phase::priming || phase == Phase::running))
    {
        observeAudioSnapshot(backend->diagnostics());
        if (!everRunning && now - audioStart >= 10000) beginDrain(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "audio-start-timeout");
    }
    const auto drainNow = GetTickCount64();
    if (phase == Phase::draining && backend && mayStopBackend(audio, drainNow, drainStart))
    {
        drainDeadlineExpired = !audio.faultDrainCompleted && audio.renderPhase != WasapiBackend::Phase::failed
            && audio.renderPhase != WasapiBackend::Phase::stopped && drainNow >= drainStart && drainNow - drainStart >= 2500;
        if (drainDeadlineExpired) latch(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "drain-timeout");
        finish(); return;
    }
    // Publish control results promptly once the corresponding transaction ends.
    // A busy status reader defers the write until the next control tick.
    const bool graphResultReady = !graphPending && graphSequence != publishedGraphResult;
    if (((phase == Phase::running && !runningPublished) || sharedModeStatusChanged || silentPrefillStatusChanged || graphResultReady || now - published >= 250) && !publish())
        beginDrain(HRESULT_FROM_WIN32(statusError), "status-write");
}
bool SystemRoute::mayRecoverSnapshot(const juce::String& reason, bool ran, bool backendStopped, bool validSnapshot,
    const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept
{
    const auto clean = [](const auto& worker)
    {
        return worker.cleanupComplete && !worker.cleanupError && !worker.winError && !worker.forced
            && worker.jobSnapshotsComplete && worker.retainedProcessesExited
            && (!worker.processId || (worker.phase == transport::WorkerProcess::Phase::stopped
                && worker.exitCodeValid && worker.exitCode == 0));
    };
    return (reason == "capture-fault" || reason == "render-fault") && ran && backendStopped && validSnapshot
        && active.processId && clean(active) && clean(other);
}
bool SystemRoute::mayWaitForReprepareCleanup(const WasapiBackend::Diagnostics& audio,
    const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept
{
    // RenderQuantum may map the same worker-stop race to E_FAIL, while
    // GraphHandoff may report ERROR_BROKEN_PIPE. Neither identifies its cause.
    // Require the explicit external worker fault, not a render-error whitelist.
    return audio.externalFault == HRESULT_FROM_WIN32(ERROR_PROCESS_ABORTED)
        && !FAILED(audio.captureError) && !FAILED(audio.keepAliveError) && !audio.conversionFailures
        && active.processId && active.sampleRate && !active.cleanupError && !active.forced
        && (!active.exitCodeValid || active.exitCode == 9) && active.winError == ERROR_PROCESS_ABORTED
        && active.initializationError == "Plugin latency or configuration changed; stopped preparation is required."
        && other.cleanupComplete && !other.cleanupError && !other.winError && !other.forced
        && other.jobSnapshotsComplete && other.retainedProcessesExited
        && (!other.processId || (other.phase == transport::WorkerProcess::Phase::stopped
            && other.exitCodeValid && other.exitCode == 0));
}
bool SystemRoute::mayWaitForCaptureFaultCleanup(const WasapiBackend::Diagnostics& audio,
    const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept
{
    const auto& fault = audio.captureFault;
    return FAILED(audio.captureError) && fault.error == audio.captureError
        && fault.stage == WasapiBackend::CaptureFaultStage::continuityRejected
        && fault.rejectReason == transport::CaptureContinuity::RejectReason::gapTooLarge
        && fault.hasPacket && fault.anchored && fault.forwardGapKnown && fault.forwardGapFrames > 0
        // beginDrain forwards this already-latched capture error to render.
        // That propagation is not an independent DSP failure; the caller also
        // requires capture-fault as the preserved first cause and a healthy DSP.
        && (!audio.externalFault || audio.externalFault == audio.captureError)
        && !FAILED(audio.keepAliveError) && !audio.conversionFailures
        && (!FAILED(audio.renderError) || audio.renderError == audio.captureError)
        && active.phase == transport::WorkerProcess::Phase::ready && active.processId && active.sampleRate
        && !active.winError && !active.cleanupError && !active.forced && !active.exitCodeValid
        && active.initializationError.empty() && active.jobSnapshotsComplete
        && other.cleanupComplete && !other.cleanupError && !other.winError && !other.forced
        && other.jobSnapshotsComplete && other.retainedProcessesExited
        && (!other.processId || (other.phase == transport::WorkerProcess::Phase::stopped
            && other.exitCodeValid && other.exitCode == 0));
}
bool SystemRoute::mayReprepareSnapshot(bool backendStopped, bool completedCapture,
    const transport::WorkerProcess::Snapshot& active, const transport::WorkerProcess::Snapshot& other) noexcept
{
    const auto complete = [](const auto& worker) { return worker.cleanupComplete && !worker.cleanupError
        && !worker.forced && worker.jobSnapshotsComplete && worker.retainedProcessesExited; };
    return backendStopped && completedCapture && active.processId && active.sampleRate
        && active.phase == transport::WorkerProcess::Phase::stopped && complete(active)
        && active.winError == ERROR_PROCESS_ABORTED && active.exitCodeValid && active.exitCode == 9
        && active.initializationError == "Plugin latency or configuration changed; stopped preparation is required."
        && complete(other) && !other.winError
        && (!other.processId || (other.phase == transport::WorkerProcess::Phase::stopped
            && other.exitCodeValid && other.exitCode == 0));
}
void SystemRoute::syncGraphSelection()
{
    if (!backend || !graphPending || !graphOffered || graphCommitted) return;
    const auto selected = backend->graphStatus();
    if (selected.request != graphSequence || !selected.committed || !selected.detached) return;
    handoff = selected; graphRetiredPid = activeWorker().snapshot().processId;
    activeAlternate = !activeAlternate; graphCommitted = true;
    workerGeneration = graphSequence; configuration.session = candidateSession;
    sessionSnapshot = candidateSnapshot;
}
bool SystemRoute::stopOtherWorker()
{
    // Detached alone also describes rejected candidates. Only the worker
    // displaced by this exact commit can relinquish its stopped-session save.
    auto& other = otherWorker();
    if (graphPending && graphCommitted && handoff.request == graphSequence
        && handoff.committed && handoff.detached && graphRetiredPid
        && graphRetiredPid == other.snapshot().processId)
    {
        const bool cleaned = other.retireAfterHandoff();
        graphRetiredForced = other.snapshot().forced;
        return cleaned;
    }
    return other.stop();
}
void SystemRoute::syncSharedModeResult() noexcept
{
    if (sharedModeResult != E_PENDING || audio.sharedModeSequence != sharedModeSequence || audio.sharedModeResult == E_PENDING)
        return;
    sharedModeResult = audio.sharedModeResult;
    if (sharedModeResult == S_OK) appliedRawOutput = audio.activeRawOutput;
    sharedModeStatusChanged = true;
}
bool SystemRoute::canSwitchSharedMode() const noexcept
{
    return backend && phase == Phase::running && !stopRequested && audioIsRunning(audio)
        && configuration.audio.outputBackend == WasapiBackend::OutputBackend::wasapi && !configuration.audio.exclusiveOutput
        && !graphPending && graphCleanupComplete && (activeAlternate ? worker : alternate).snapshot().cleanupComplete
        && sharedModeResult != E_PENDING && silentPrefillResult != E_PENDING && sharedModeSequence < UINT64_MAX
        && audio.sharedModeReady && audio.sharedModeBufferFrames > 0;
}
void SystemRoute::pollSharedMode(uint64_t now)
{
    if (sharedModeResult == E_PENDING)
    {
        // Keep graph replacement blocked until the render thread acknowledges
        // completion or the backend has joined during drain.
        if (phase != Phase::draining && now >= sharedModeDeadline)
            beginDrain(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "shared-mode-timeout");
        return;
    }
    if (phase != Phase::running || stopRequested || !backend || configuration.audio.entryGate
        || configuration.audio.outputBackend != WasapiBackend::OutputBackend::wasapi || configuration.audio.exclusiveOutput
        || routeDirectory == juce::File() || !ownerCreated || sharedModeSequence == UINT64_MAX) return;

    const auto sequence = sharedModeSequence + 1;
    const auto pid = GetCurrentProcessId();
    const auto file = sharedModeRequestFile(routeDirectory, pid, ownerCreated, sequence);
    juce::var request;
    const auto read = readSharedModeRequest(file, request);
    if (read == ERROR_FILE_NOT_FOUND || read == ERROR_PATH_NOT_FOUND || read == ERROR_SHARING_VIOLATION
        || (read && read != ERROR_INVALID_DATA && !file.existsAsFile())) return;

    const bool ready = runningPublished && canSwitchSharedMode();
    sharedModeSequence = sequence;
    sharedModeStatusChanged = true;
    if (read) sharedModeResult = HRESULT_FROM_WIN32(read);
    else if (!sharedModeRequestMatches(request, pid, ownerCreated, sequence, graphSequence,
        juce::String(configuration.audio.renderId.c_str()), effectiveRawOutput()))
        sharedModeResult = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    else if (!ready || !backend->requestSharedOutputMode(sequence, bool(request["raw"])))
        sharedModeResult = HRESULT_FROM_WIN32(ERROR_BUSY);
    else
    {
        sharedModeResult = E_PENDING;
        sharedModeDeadline = now + 2500;
    }
}
int SystemRoute::effectivePrefill() const noexcept
{
    return int(audio.silentPrefillEnabled && audio.clock.liveTargetFrames
        ? audio.clock.liveTargetFrames : configuration.audio.targetInputFrames);
}
bool SystemRoute::canAdjustSilentPrefill() const noexcept
{
    return backend && phase == Phase::running && runningPublished && !stopRequested && audioIsRunning(audio)
        && audio.silentPrefillEnabled && !configuration.audio.entryGate && !graphPending && graphCleanupComplete
        && sharedModeResult != E_PENDING && silentPrefillResult != E_PENDING && silentPrefillSequence < UINT64_MAX;
}
void SystemRoute::pollSilentPrefill(uint64_t now)
{
    const auto pid = GetCurrentProcessId();
    const juce::String output(configuration.audio.renderId.c_str());
    if (silentPrefillResult == E_PENDING)
    {
        if (!backend || phase != Phase::running || stopRequested)
        {
            if (backend) backend->cancelSilentPrefill();
            silentPrefillResult = E_ABORT;
        }
        else if (!audio.clock.silentRetargetPending)
        {
            silentPrefillResult = effectivePrefill() == silentPrefillRequested ? S_OK
                : FAILED(silentPrefillCancellation) ? silentPrefillCancellation : E_ABORT;
        }
        else if (SUCCEEDED(silentPrefillCancellation))
        {
            const auto file = silentPrefillRequestFile(routeDirectory, pid, ownerCreated, silentPrefillSequence, true);
            juce::var cancel;
            const bool cancelled = file.existsAsFile() && readSharedModeRequest(file, cancel) == ERROR_SUCCESS
                && silentPrefillRequestMatches(cancel, pid, ownerCreated, silentPrefillSequence, graphSequence, output, effectivePrefill())
                && int(cancel["desiredFrames"]) == 0;
            if (cancelled || now >= silentPrefillDeadline)
            {
                silentPrefillCancellation = HRESULT_FROM_WIN32(cancelled ? ERROR_CANCELLED : ERROR_TIMEOUT);
                backend->cancelSilentPrefill();
            }
        }
        if (silentPrefillResult != E_PENDING) silentPrefillStatusChanged = true;
        return;
    }
    if (!audio.silentPrefillEnabled || phase != Phase::running || stopRequested || !backend
        || !ownerCreated || routeDirectory == juce::File() || silentPrefillSequence == UINT64_MAX) return;
    const auto sequence = silentPrefillSequence + 1;
    const auto file = silentPrefillRequestFile(routeDirectory, pid, ownerCreated, sequence);
    if (!file.existsAsFile()) return;
    juce::var request;
    const auto read = readSharedModeRequest(file, request);
    if (read == ERROR_FILE_NOT_FOUND || read == ERROR_SHARING_VIOLATION) return;

    const bool ready = canAdjustSilentPrefill();
    silentPrefillSequence = sequence;
    silentPrefillStatusChanged = true;
    const int desired = int(request["desiredFrames"]);
    if (read) silentPrefillResult = HRESULT_FROM_WIN32(read);
    else if (!silentPrefillRequestMatches(request, pid, ownerCreated, sequence, graphSequence, output, effectivePrefill())
        || desired < 512 || desired > int(configuration.audio.targetInputFrames) || desired % int(transport::frames)
        || desired == effectivePrefill())
        silentPrefillResult = E_INVALIDARG;
    else if (!ready || !backend->requestSilentPrefill(uint32_t(desired)))
        silentPrefillResult = HRESULT_FROM_WIN32(ERROR_BUSY);
    else
    {
        silentPrefillRequested = desired;
        silentPrefillDeadline = now + 15000;
        silentPrefillResult = E_PENDING;
        silentPrefillCancellation = S_OK;
    }
}

void SystemRoute::pollGraph(uint64_t now)
{
    using P = transport::GraphHandoff::Phase;
    if (!graphPending)
    {
        if (graphSequence == UINT64_MAX || !otherWorker().snapshot().cleanupComplete) return;
        const auto next = graphSequence + 1;
        const auto file = graphRequestFile(routeDirectory, next);
        juce::var root; const auto read = readGraphFile(file, root);
        if (read == ERROR_FILE_NOT_FOUND || read == ERROR_PATH_NOT_FOUND || read == ERROR_SHARING_VIOLATION) return;
        graphSequence = next; graphCommitted = false; graphNewPid = graphRetiredPid = 0;
        graphDeadline = 0;
        graphRetiredForced = false; handoff = {}; graphError = 0; graphPhase = "loading";
        graphInitializationError.clear();
        graphCleanupComplete = true;
        if (read || !graphRequestIdentity(root, next, GetCurrentProcessId(), ownerCreated))
        { graphError = read ? read : ERROR_INVALID_DATA; graphPhase = "rejected"; return; }
        const auto directory = routeDirectory.getChildFile("worker-generation-" + juce::String(std::to_string(next)));
        if (directory.exists() || directory.createDirectory().failed())
        { graphError = ERROR_ALREADY_EXISTS; graphPhase = "rejected"; return; }
        candidateSession = file; candidateSnapshot = directory.getChildFile("worker-session.aura");
        graphPending = true; graphOffered = false; graphStarted = now; graphDeadline = 0; graphCleanupComplete = false;
        if (!otherWorker().launch(ownExecutable.getFullPathName().toWideCharPointer(), file.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, candidateSnapshot.getFullPathName().toWideCharPointer(), configuration.audio.outputRate))
        {
            graphError = otherWorker().snapshot().winError ? otherWorker().snapshot().winError : ERROR_GEN_FAILURE;
            graphInitializationError = otherWorker().snapshot().initializationError;
            graphCleanupComplete = otherWorker().stop(); graphPhase = "rejected"; graphPending = false;
            if (!graphCleanupComplete) beginDrain(E_FAIL, "candidate-cleanup");
            return;
        }
        graphNewPid = otherWorker().snapshot().processId;
    }
    if (graphOffered)
    {
        handoff = backend->graphStatus();
        // committed is published only after all retired mapping references are
        // cleared. This control owner can now stop/unmap that exact old worker.
        syncGraphSelection();
    }
    if (!graphCommitted)
    {
        const auto candidate = otherWorker().poll();
        if (!graphOffered && candidate.phase == transport::WorkerProcess::Phase::ready)
        {
            if (!graphDeadline && !graphWarmupDeadline(graphStarted, configuration.audio.outputRate,
                configuration.audio.workerQuanta, candidate.warmupCoverageSamples,
                activeWorker().snapshot().latencyFrames, candidate.latencyFrames, graphDeadline))
            {
                graphError = ERROR_INVALID_DATA; graphCleanupComplete = otherWorker().stop();
                graphPending = false; graphPhase = "rejected";
                if (!graphCleanupComplete) beginDrain(E_FAIL, "candidate-cleanup");
                return;
            }
            // Preparing/polling can outlive the tick captured by the caller.
            // Never first-publish an already expired candidate to render.
            if (GetTickCount64() >= graphDeadline)
            {
                graphError = ERROR_TIMEOUT; graphCleanupComplete = otherWorker().stop();
                graphPending = false; graphPhase = "rejected";
                if (!graphCleanupComplete) beginDrain(E_FAIL, "candidate-cleanup");
                return;
            }
            if (backend->offerGraph(*otherWorker().channel(), graphSequence, otherWorker().inputReadyEvent())) graphOffered = true;
            else
            {
                graphError = ERROR_INVALID_DATA; graphCleanupComplete = otherWorker().stop();
                graphPhase = "rejected"; graphPending = false;
                if (!graphCleanupComplete) beginDrain(E_FAIL, "candidate-cleanup");
                return;
            }
        }
        if (candidate.phase == transport::WorkerProcess::Phase::failed
            || (graphDeadline ? GetTickCount64() >= graphDeadline : GetTickCount64() - graphStarted >= 12000))
        {
            graphError = candidate.winError ? candidate.winError : ERROR_TIMEOUT;
            graphInitializationError = candidate.initializationError;
            if (graphOffered) backend->cancelGraph(graphError);
            else
            {
                graphCleanupComplete = otherWorker().stop(); graphPending = false; graphPhase = "rejected";
                if (!graphCleanupComplete) beginDrain(E_FAIL, "candidate-cleanup");
                return;
            }
        }
    }
    if (!graphOffered) return;
    handoff = backend->graphStatus();
    // A render commit can race the earlier observation in this same poll.
    // Defer ownership exchange to the next poll; never clean the newly active
    // candidate using a stale 'not committed' control observation.
    if (handoff.request != graphSequence || handoff.committed != graphCommitted) return;
    switch (handoff.phase)
    {
    case P::offered: graphPhase = "offered"; break;
    case P::warming: graphPhase = "warming"; break;
    case P::fadingOut: graphPhase = "fading-out"; break;
    case P::restoring: graphPhase = "restoring"; break;
    case P::silent: graphPhase = "silent"; break;
    case P::fadingIn: graphPhase = "fading-in"; break;
    case P::completed: graphPhase = "completed"; break;
    case P::rejected: graphPhase = "rejected"; break;
    case P::faulted: graphPhase = "faulted"; break;
    default: break;
    }
    // Cancellation is only a request. A render commit may win the race after
    // an earlier owner snapshot; its matching outcome replaces that provisional
    // reason. Actual route/cleanup faults remain independently latched.
    graphError = handoff.error;
    if (handoff.detached && !graphCleanupComplete)
    {
        graphCleanupComplete = stopOtherWorker();
        if (!graphCleanupComplete) { beginDrain(E_FAIL, "graph-retired-cleanup"); return; }
    }
    if (handoff.phase == P::completed && backend->graphSubmittedRequest() != graphSequence) graphPhase = "submission-pending";
    if ((handoff.phase == P::rejected || (handoff.phase == P::completed && backend->graphSubmittedRequest() == graphSequence)) && graphCleanupComplete)
    { graphPending = false; graphOffered = false; backend->acknowledgeGraph(); }
}
juce::var SystemRoute::status() const
{
    auto* object = new juce::DynamicObject();
    auto set = [&](const char* key, const juce::var& value) { object->setProperty(key, value); };
    set("schema", "aura-system-route-v1"); set("revision", juce::int64(revision));
    set("graphHandoffCapability", graphHandoffCapability);
    set("ownerPid", juce::int64(GetCurrentProcessId())); set("ownerCreated", juce::String(ownerCreated));
    set("stopEvent", juce::String(stopName.c_str())); set("phase", phaseName(phase));
    set("terminal", terminal()); set("everRunning", everRunning); set("error", errorCode); set("reason", errorReason);
    if (preflightUnavailableEndpoint != WasapiBackend::UnavailableEndpoint::none)
        set("preflightUnavailableEndpoint", preflightUnavailableEndpoint == WasapiBackend::UnavailableEndpoint::input ? "input" : "output");
    set("statusError", juce::int64(statusError)); set("workerPid", juce::int64(process.processId));
    set("workerControl", process.phase == transport::WorkerProcess::Phase::ready
        ? juce::String(((activeAlternate ? alternate : worker).mappingName() + L"-Control").c_str()) : juce::String());
    set("workerGeneration", juce::String(std::to_string(workerGeneration)));
    set("graphSequence", juce::String(std::to_string(graphSequence))); set("graphPhase", graphPhase);
    set("sharedModeReady", canSwitchSharedMode());
    set("sharedModeSequence", juce::String(std::to_string(sharedModeSequence)));
    set("sharedModeResult", sharedModeResult);
    set("sharedModeBufferFrames", backend ? int(audio.sharedModeBufferFrames) : 0);
    set("graphCommitted", graphCommitted); set("graphCleanupComplete", graphCleanupComplete);
    set("graphDeadline", juce::String(std::to_string(graphDeadline)));
    set("graphHistoryKind", static_cast<int>(handoff.historyKind));
    set("graphHistorySamples", juce::String(std::to_string(handoff.historySamples)));
    set("graphWarmupCoverageSamples", juce::String(std::to_string(handoff.warmupCoverageSamples)));
    set("graphWarmupRequiredQuanta", juce::String(std::to_string(handoff.warmupRequiredQuanta)));
    set("graphWarmupClass", handoff.historyKind == transport::HistoryKind::finite ? "finite-stable-controls"
        : handoff.historyKind == transport::HistoryKind::unknown ? "approximate-cold-start" : "unprepared");
    set("graphNewPid", juce::int64(graphNewPid)); set("graphRetiredPid", juce::int64(graphRetiredPid));
    set("graphRetiredForced", graphRetiredForced); set("graphError", juce::int64(graphError));
    set("graphInitializationError", juce::String::fromUTF8(graphInitializationError.c_str()));
    set("graphFirstSequence", juce::String(std::to_string(handoff.firstSequence)));
    set("graphCommitSequence", juce::String(std::to_string(handoff.commitSequence)));
    set("graphAcceptedCandidate", juce::String(std::to_string(handoff.acceptedCandidate)));
    set("graphOldLatency", int(handoff.oldLatency)); set("graphNewLatency", int(handoff.newLatency));
    set("graphSilenceFrames", int(handoff.silenceFrames));
    set("graphTimelineShift", juce::int64(handoff.silenceFrames) + handoff.oldLatency - handoff.newLatency);
    set("workerError", juce::int64(process.winError)); set("workerInitializationErrorAvailable", !process.initializationError.empty());
    set("workerInitializationError", juce::String::fromUTF8(process.initializationError.c_str()));
    set("sessionSnapshotSaved", sessionSnapshotSaved);
    set("sessionSnapshotRecoverable", sessionSnapshotRecoverable);
    set("sessionSnapshotReprepare", sessionSnapshotReprepare);
    set("workerExitCodeValid", process.exitCodeValid); set("workerExitCode", juce::int64(process.exitCode));
    set("workerForced", process.forced); set("workerCleanupError", juce::int64(process.cleanupError));
    set("workerCleanupComplete", process.cleanupComplete);
    set("workerRetainedDescendants", juce::int64(process.retainedDescendants));
    set("workerJobSnapshotsComplete", process.jobSnapshotsComplete); set("workerRetainedProcessesExited", process.retainedProcessesExited);
    set("workerLatencyFrames", int(process.latencyFrames)); set("backendStopCompleted", backendStopCompleted);
    set("capturePhase", int(audio.capturePhase)); set("renderPhase", int(audio.renderPhase));
    set("entryGate", juce::String(entryName.c_str()));
    set("capturePrepared", audio.capturePrepared); set("renderArmed", audio.renderArmed);
    set("captureEverStarted", audio.captureStarted); set("renderEverStarted", audio.renderStarted); set("keepAliveEverStarted", audio.keepAliveStarted);
    set("captureError", audio.captureError); set("renderError", audio.renderError); set("externalFault", audio.externalFault);
    set("dspFramesSubmitted", juce::int64(audio.submittedDspFrames)); set("srcFramesRendered", juce::int64(audio.clock.renderedFrames));
    set("captureSignalEnergy", audio.captureSignalEnergy); set("renderSignalEnergy", audio.renderSignalEnergy);
    set("captureSignalFrames", juce::int64(audio.captureSignalFrames)); set("renderSignalFrames", juce::int64(audio.renderSignalFrames));
    set("renderEncodedSignalFrames", juce::int64(audio.outputIsFloat ? audio.renderSignalFrames : audio.renderEncodedSignalFrames));
    set("captureTestToneFrames", juce::int64(audio.captureTestToneFrames));
    if (configuration.audio.outputBackend == WasapiBackend::OutputBackend::wasapi)
    {
        set("renderTestToneFrames", juce::int64(audio.renderTestToneFrames));
        set("renderTestLeftEnd", juce::int64(audio.renderTestIsolatedEnd[0]));
        set("renderTestRightEnd", juce::int64(audio.renderTestIsolatedEnd[1]));
    }
    set("captureTestObservedFrames", juce::int64(audio.captureTestObservedFrames));
    set("captureTestPeakFrames", juce::int64(audio.captureTestPeakFrames));
    set("captureTestLeftEnd", juce::int64(audio.captureTestIsolatedEnd[0]));
    set("captureTestRightEnd", juce::int64(audio.captureTestIsolatedEnd[1]));
    set("renderPeakObserved", audio.renderPeakObserved); set("renderPeakValid", audio.renderPeakValid);
    set("renderSamplePeak", audio.renderSamplePeak); set("renderEstimatedPeak", audio.renderEstimatedPeak);
    set("renderRecentClipping", audio.renderRecentClipping);
    set("renderRecentEstimatedOverload", audio.renderRecentEstimatedOverload);
    set("renderLatestOverloadPeak", audio.renderLatestOverloadPeak);
    set("timingTraceSeconds", int(configuration.audio.timingTraceSeconds));
    if (streamAdmission)
        set("awaitingStreamAdmission", phase == Phase::workerStarting && streamAdmissionDeadline != 0);
    if (configuration.audio.timingTraceSeconds)
    {
        if (workerLaunchQpc) set("workerLaunchQpc", juce::String(std::to_string(workerLaunchQpc)));
        if (workerReadyQpc) set("workerReadyQpc", juce::String(std::to_string(workerReadyQpc)));
        if (backendReleasedQpc) set("backendReleasedQpc", juce::String(std::to_string(backendReleasedQpc)));
        if (workersReleasedQpc) set("workersReleasedQpc", juce::String(std::to_string(workersReleasedQpc)));
    }
    set("diagnosticsDirectoryExplicit", diagnosticDirectory.isExplicit());
    set("diagnosticsDirectory", diagnosticDirectory.directory().getFullPathName());
    set("diagnosticsDirectoryError", juce::int64(diagnosticDirectory.error()));
    set("deadlineTimingExportAttempted", deadlineTimingExportAttempted);
    set("deadlineTimingError", juce::int64(deadlineTimingError));
    if (submissionCadence.intervals)
    {
        set("outputSubmissionIntervals", juce::int64(submissionCadence.intervals));
        set("outputSubmissionMeanMs", submissionCadence.meanMs);
        set("outputSubmissionLongestMs", submissionCadence.longestMs);
    }
    if (inputQueueTiming.observations)
    {
        set("inputQueueObservations", juce::int64(inputQueueTiming.observations));
        set("inputQueueMeanMs", inputQueueTiming.meanMs);
        set("inputQueueMaxMs", inputQueueTiming.maxMs);
    }
    set("timingTraceExportAttempted", timingTraceExportAttempted); set("timingTraceSaved", timingTrace.saved);
    set("timingTraceFile", configuration.audio.timingTraceSeconds ? "timing-trace.bin" : "");
    set("timingTraceError", juce::int64(timingTrace.error)); set("timingTracePreparationError", timingTrace.preparationError);
    set("timingTraceFlags", int(timingTrace.flags));
    set("timingTraceInputFrames", juce::int64(timingTrace.inputFrames)); set("timingTraceOutputFrames", juce::int64(timingTrace.outputFrames));
    set("timingTraceCapturePackets", juce::int64(timingTrace.capturePackets)); set("timingTraceRenderPackets", juce::int64(timingTrace.renderPackets));
    set("timingTraceClockObservations", juce::int64(timingTrace.clockObservations));
    set("outputLineageSaved", timingTrace.lineageSaved); set("outputLineageError", juce::int64(timingTrace.lineageError));
    set("clockStatus", int(audio.clock.status));
    set("clockRecoveryEpisodes", juce::int64(audio.clock.recoveryEpisodes));
    set("clockInsertedOutputFrames", juce::int64(audio.clock.insertedOutputFrames));
    set("clockRecoveryBudgetOutputFrames", int(audio.clock.recoveryBudgetOutputFrames));
    set("clockIdleInsertedOutputFrames", juce::int64(audio.clock.idleInsertedOutputFrames));
    set("clockIdleRecoveryBudgetOutputFrames", int(audio.clock.idleRecoveryBudgetOutputFrames));
    set("clockIdleTrimmedInputFrames", juce::int64(audio.clock.idleTrimmedInputFrames));
    set("clockStartupTrimmedInputFrames", int(audio.clock.startupTrimmedInputFrames));
    set("clockRecoveryActive", audio.clock.recoveryActive);
    if (audio.clock.status != ClockBridge::Status::unprepared)
    {
        set("clockBufferedInputFrames", audio.clock.bufferedInputFrames);
        set("clockInputCapacityFrames", int(audio.clock.capacityFrames));
        // The bridge retains its preparation target for startup diagnostics.
        // Only the raw-input silent retarget path changes the running goal.
        const bool liveQueue = audio.silentPrefillEnabled && !configuration.audio.asioCaptureInput
            && !audio.source.fixedSrcActive && audio.clock.liveTargetFrames != 0;
        set("clockInputTargetFrames", int(liveQueue ? audio.clock.liveTargetFrames : audio.clock.targetFrames));
        set("clockCorrectionPpm", audio.clock.correctionPpm);
        set("clockStartupInitialInputFrames", audio.clock.startupInitialInputFrames);
        set("clockStartupMeanErrorInputFrames", audio.clock.startupMeanErrorInputFrames);
        set("clockStartupObservedOutputFrames", juce::int64(audio.clock.startupObservedOutputFrames));
        set("clockStartupReferenceInputFrames", audio.clock.startupReferenceInputFrames);
        set("clockStartupReferenceState", int(audio.clock.startupReferenceState));
        set("clockStartupReferenceMode", int(audio.clock.startupReferenceMode));
        set("clockRatePath", int(audio.clock.clockRatePath));
        set("clockRateFallbackReason", int(audio.clock.clockRateFallbackReason));
        set("clockRateReadinessFailure", int(audio.clock.clockRateReadinessFailure));
        set("clockObservedCapturePpm", audio.clock.clockObservedCapturePpm);
        set("clockObservedRenderPpm", audio.clock.clockObservedRenderPpm);
        set("clockStartupReferenceDelaySeconds", audio.clock.startupReferenceDelaySeconds);
        set("clockStartupReserveExclusion", int(audio.clock.startupReserveExclusion));
        set("clockStartupReservePacketFrames", int(audio.clock.startupReservePacketFrames));
        set("clockStartupReserveObservedOutputFrames", juce::int64(audio.clock.startupReserveObservedOutputFrames));
        set("clockStartupReserveMeanInputFrames", audio.clock.startupReserveMeanInputFrames);
        set("clockStartupReserveMinimumInputFrames", audio.clock.startupReserveMinimumInputFrames);
        set("clockStartupRepairReserveFrames", int(audio.clock.startupRepairReserveFrames));
    }
    set("inputRate", int(audio.inputRate)); set("outputRate", int(configuration.audio.outputRate));
    set("sourceMode", configuration.audio.asioCaptureInput ? "asio-input" : configuration.audio.loopback ? "loopback" : "capture");
    set("sourceId", juce::String(configuration.audio.captureId.c_str()));
    set("outputId", juce::String(configuration.audio.renderId.c_str()));
    set("outputBackend", configuration.audio.outputBackend == WasapiBackend::OutputBackend::asio ? "asio" : "wasapi");
    if (configuration.audio.outputBackend == WasapiBackend::OutputBackend::asio)
    {
        set("asioDriverId", juce::String(configuration.audio.asioDriverId.c_str()));
        set("asioLeftChannel", int(configuration.audio.asioLeftChannel));
        set("asioRightChannel", int(configuration.audio.asioRightChannel));
        set("asioOutputLatencyKnown", audio.asioOutputLatencyKnown);
        set("asioOutputLatencyFrames", int(audio.asioOutputLatencyFrames));
        set("asioMinFrames", juce::int64(audio.asioMinFrames)); set("asioMaxFrames", juce::int64(audio.asioMaxFrames));
        set("asioPreferredFrames", juce::int64(audio.asioPreferredFrames)); set("asioGranularity", audio.asioGranularity);
        set("asioNativeType", audio.asioNativeType); set("asioRecoveryGuardRequested", configuration.audio.asioRecoveryGuard.enabled);
        if (configuration.audio.asioCaptureInput)
        {
            set("asioInputLeftChannel", int(configuration.audio.asioInputLeftChannel));
            set("asioInputRightChannel", int(configuration.audio.asioInputRightChannel));
            set("asioInputLatencyKnown", audio.asioInputLatencyKnown);
            set("asioInputLatencyFrames", juce::int64(audio.asioInputLatencyFrames));
            set("asioInputPaddingFrames", int(audio.asioInputPaddingFrames));
            set("asioAcceptedInputFrames", juce::int64(audio.asioAcceptedInputFrames));
        }
        if (!configuration.asioSystemEntry.isVoid())
        {
            set("asioSystemEntry", configuration.asioSystemEntry);
            set("entryStage", audio.renderArmed && !audio.renderStarted ? "asio-before-open" : "asio-native");
        }
    }
    set("workerPreparedRate", int(process.sampleRate)); set("outputClientRate", int(audio.outputClientRate));
    set("outputMode", configuration.audio.exclusiveOutput ? "exclusive" : effectiveRawOutput() ? "shared-raw" : "shared");
    set("requestedOutputFormat", outputSampleFormatToken(configuration.audio.outputFormat));
    set("requestedOutputPeriodFrames", int(configuration.audio.outputPeriodFrames));
    set("actualPeriodFrames", int(audio.actualPeriodFrames)); set("renderBufferFrames", int(audio.renderBufferFrames));
    if (configuration.audio.outputBackend == WasapiBackend::OutputBackend::wasapi && audio.renderStarted
        && sharedModeResult != E_PENDING && audio.sharedModeResult != E_PENDING
        && audio.activeRawOutput == effectiveRawOutput() && audio.wasapiOutputStreamLatency100ns >= 0)
        set("wasapiOutputStreamLatency100ns", juce::int64(audio.wasapiOutputStreamLatency100ns));
    set("captureBufferFrames", int(audio.captureBufferFrames)); set("workerReserveFrames", int(configuration.audio.workerQuanta * transport::frames));
    set("stereoDownmix", configuration.audio.stereoDownmix);
    set("inputChannels", int(audio.inputChannels)); set("inputChannelMask", juce::int64(audio.inputChannelMask));
    set("inputStereoDownmix", audio.inputStereoDownmix);
    if (audio.inputStereoDownmix)
        if (const auto* layout = PcmCodec::downmixLayout(audio.inputChannels, audio.inputChannelMask))
            set("inputConversion", juce::String(layout->name) + "->2.0"
                + ((audio.inputChannelMask & 0x08) ? "; LFE omitted" : "")
                + "; fixed headroom " + juce::String(layout->headroomDb, 2) + " dB");
    set("capturePcmScope", configuration.audio.asioCaptureInput
        ? "Selected same-provider ASIO stereo input after native decode; first native block discarded; no capture SRC/drift conversion."
        : "Stereo after decode and selected channel conversion, before concealment/SRC/DSP; not native multichannel PCM.");
    set("exclusiveInput", configuration.audio.exclusiveInput);
    set("inputPcm24In32", configuration.audio.inputPcm24In32);
    set("requestedInputSampleRate", int(configuration.audio.inputSampleRate));
    set("inputPeriodFrames", int(configuration.audio.inputPeriodFrames));
    set("inputExclusive", audio.inputExclusive);
    set("inputContainerBits", int(audio.inputContainerBits)); set("inputValidBits", int(audio.inputValidBits));
    set("inputIsFloat", audio.inputIsFloat);
    set("actualInputPeriodFrames", int(audio.actualInputPeriodFrames));
    set("retainStartupReserve", configuration.audio.retainStartupReserve);
    set("experimentalClockRate", configuration.audio.experimentalClockRate);
    set("highQualitySrc", configuration.audio.highQualitySrc);
    set("fixedSrcActive", audio.source.fixedSrcActive);
    set("clockInputRate", int(audio.source.clockInputRate));
    set("clockFrameUnit", configuration.audio.asioCaptureInput ? "native-asio-input" : audio.source.fixedSrcActive ? "converted-input" : "raw-input");
    set("fixedFirstOutputRequiredRawFrames", int(audio.source.firstOutputRequiredRawFrames));
    set("fixedReadyPrefixRawFrames", int(audio.source.readyPrefixRawFrames));
    set("fixedRawPacketReserveFrames", int(audio.source.rawPacketReserveFrames));
    set("fixedRequiredRawTargetFrames", int(audio.source.requiredRawTargetFrames));
    set("fixedNormalizedTargetFrames", int(audio.source.normalizedTargetFrames));
    if (configuration.audio.experimentalClockRate)
        set("experimentalClockRateClaimLimit", "Uncalibrated reported clocks. v194 reported+100ppm/true0 fails mean8.414889ppm/std26.882460ppm; missing timestamps PI std8.919625ppm fails. Necessary headroom check has no stopping proof; experimental and not fully qualified.");
    set("prefillFrames", effectivePrefill()); set("outputContainerBits", int(audio.outputContainerBits));
    if (audio.silentPrefillEnabled)
    {
        set("startupPrefillFrames", int(configuration.audio.targetInputFrames));
        set("silentPrefillAvailable", canAdjustSilentPrefill());
        set("silentPrefillSequence", juce::String(std::to_string(silentPrefillSequence)));
        set("silentPrefillResult", silentPrefillResult);
        set("silentPrefillTrimmedFrames", juce::int64(audio.clock.silentRetargetTrimmedInputFrames));
        set("silentPrefillInsertedFrames", juce::int64(audio.clock.silentRetargetInsertedOutputFrames));
    }
    set("outputValidBits", int(audio.outputValidBits)); set("outputIsFloat", audio.outputIsFloat); set("outputDither", audio.outputDither);
    set("outputDuckingState", int(audio.outputDucking.state)); set("outputDuckingError", int(audio.outputDucking.error));
    if (const auto& effects = audio.startupOutputEffects; effects && audio.renderStarted)
    {
        juce::var readout(new juce::DynamicObject);
        juce::Array<juce::var> entries;
        auto error = effects->error;
        for (const auto& effect : effects->effects)
        {
            wchar_t guid[39]{};
            if (StringFromGUID2(effect.id, guid, 39) != 39) { error = E_UNEXPECTED; break; }
            juce::var entry(new juce::DynamicObject);
            entry.getDynamicObject()->setProperty("id", juce::String(guid));
            entry.getDynamicObject()->setProperty("state", int(effect.state));
            entries.add(std::move(entry));
        }
        readout.getDynamicObject()->setProperty("hresult", int(error));
        readout.getDynamicObject()->setProperty("effects", SUCCEEDED(error) ? juce::var(std::move(entries)) : juce::var(juce::Array<juce::var>{}));
        set("startupOutputEffects", readout);
    }
    set("conversionFailures", juce::int64(audio.conversionFailures)); set("outputClippedSamples", juce::int64(audio.outputClippedSamples));
    set("deadlineMisses", juce::int64(audio.deadlineMisses)); set("lateDropped", juce::int64(audio.lateDropped));
    set("graphCandidateDeadlineMisses", juce::int64(audio.graphCandidateDeadlineMisses));
    set("graphCandidateLateDropped", juce::int64(audio.graphCandidateLateDropped));
    set("stoppedOnActiveDeadline", audio.stoppedOnActiveDeadline);
    set("sharedWriteDeferrals", juce::int64(audio.sharedWriteDeferrals));
    set("discontinuities", juce::int64(audio.discontinuities)); set("timestampErrors", juce::int64(audio.timestampErrors));
    if (!configuration.audio.asioCaptureInput)
    {
        set("discontinuitiesBeforeRenderStart", juce::int64(audio.discontinuitiesBeforeRenderStart));
        if (audio.firstCapturePacketDiscontinuity >= 0)
            set("firstCapturePacketDiscontinuity", audio.firstCapturePacketDiscontinuity != 0);
    }
    set("captureRecoveries", juce::int64(audio.captureRecoveries));
    set("captureConcealedFrames", juce::int64(audio.captureConcealedFrames));
    set("captureWaveformConcealedFrames", juce::int64(audio.captureWaveformConcealedFrames));
    const auto& captureFault = audio.captureFault;
    set("captureFaultStage", WasapiBackend::captureFaultName(captureFault.stage));
    set("captureFaultError", captureFault.error);
    set("captureContinuityReject", transport::CaptureContinuity::rejectName(captureFault.rejectReason));
    set("captureFaultHasPacket", captureFault.hasPacket); set("captureFaultAnchored", captureFault.anchored);
    set("captureFaultForwardGapKnown", captureFault.forwardGapKnown);
    // Unsigned frame positions can exceed JSON's signed integer range. Preserve
    // them exactly, including overflow-rejection evidence, as decimal strings.
    set("captureFaultPacketPosition", juce::String(std::to_string(captureFault.position)));
    set("captureFaultExpectedPosition", juce::String(std::to_string(captureFault.expectedPosition)));
    set("captureFaultForwardGapFrames", juce::String(std::to_string(captureFault.forwardGapFrames)));
    set("captureFaultPacketFrames", juce::int64(captureFault.packetFrames));
    set("captureFaultPacketFlags", juce::int64(captureFault.packetFlags));
    set("captureFaultInputRate", juce::int64(captureFault.inputRate));
    set("captureFaultClockStatus", int(captureFault.clockStatus));
    set("captureFaultClockBufferedInputFrames", captureFault.bufferedInputFrames);
    set("keepAliveError", audio.keepAliveError); set("keepAliveFramesSubmitted", juce::int64(audio.keepAliveSubmittedFrames));
    set("captureProgressTimeouts", juce::int64(audio.captureProgressTimeouts)); set("drainCompleted", audio.faultDrainCompleted);
    set("sharedCaptureTimedPolls", juce::int64(audio.sharedCaptureTimedPolls));
    set("sharedCaptureEmptyTimedPolls", juce::int64(audio.sharedCaptureEmptyTimedPolls));
    set("sharedCaptureTimedFrames", juce::int64(audio.sharedCaptureTimedFrames));
    set("drainDeadlineExpired", drainDeadlineExpired); set("uptimeMs", juce::int64(GetTickCount64() - started));
    return juce::var(object);
}
bool SystemRoute::publish(bool terminalWrite)
{
    if (statusHandle == INVALID_HANDLE_VALUE) return false;
    ++revision;
    const auto json = juce::JSON::toString(status());
    const auto bytes = json.getNumBytesAsUTF8();
    // A lawful status reader is not an audio fault. Normal polling retries on
    // its next tick. Final publication has a finite control-thread retry budget.
    const auto deadline = GetTickCount64() + 100;
    for (;;)
    {
        FileLock lock(statusHandle, true);
        if (!lock.locked)
        {
            const auto error = GetLastError();
            if (error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING)
            {
                if (!terminalWrite) return true; // Deferred; published timestamp is unchanged.
                if (GetTickCount64() < deadline) { Sleep(5); continue; }
                statusError = ERROR_TIMEOUT; return false;
            }
            statusError = error; return false;
        }
        LARGE_INTEGER beginning{}; DWORD written = 0;
        if (bytes >= statusLimit || !SetFilePointerEx(statusHandle, beginning, nullptr, FILE_BEGIN)
            || !WriteFile(statusHandle, json.toRawUTF8(), DWORD(bytes), &written, nullptr) || written != bytes || !SetEndOfFile(statusHandle))
        { statusError = GetLastError(); if (!statusError) statusError = ERROR_WRITE_FAULT; return false; }
        published = GetTickCount64();
        if (!graphPending) publishedGraphResult = graphSequence;
        sharedModeStatusChanged = false;
        silentPrefillStatusChanged = false;
        if (phase == Phase::running) runningPublished = true;
        return true;
    }
}
juce::var SystemRoute::readStatus(const juce::File& file, juce::String& error)
{
    error.clear();
    OwnedHandle handle{CreateFileW(file.getFullPathName().toWideCharPointer(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (handle.h == INVALID_HANDLE_VALUE) { error = "Status file unavailable."; return {}; }
    FileLock lock(handle.h, false);
    if (!lock.locked) { error = "Status file busy; retry."; return {}; }
    return readLockedStatus(handle.h, error);
}
juce::var SystemRoute::readLockedStatus(HANDLE handle, juce::String& error, juce::MemoryBlock* bytes,
                                       const juce::MemoryBlock* admittedBytes)
{
    juce::MemoryBlock content;
    readLockedStatusBytes(handle, error, content, admittedBytes);
    if (error.isNotEmpty() || content.getSize() == 0) return {};
    auto root = decodeStatus(content, error);
    if (bytes && error.isEmpty()) bytes->swapWith(content);
    return root;
}
void SystemRoute::readLockedStatusBytes(HANDLE handle, juce::String& error, juce::MemoryBlock& bytes,
                                         const juce::MemoryBlock* admittedBytes)
{
    error.clear();
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart <= 0 || size.QuadPart >= statusLimit)
    { error = "Invalid status size."; return; }
    std::array<char, statusLimit> buffer; DWORD read = 0;
    if (!ReadFile(handle, buffer.data(), DWORD(size.QuadPart), &read, nullptr) || read != size.QuadPart)
    { error = "Invalid status snapshot."; return; }
    if (!admittedBytes || !admittedBytes->matches(buffer.data(), read))
        bytes.replaceAll(buffer.data(), read);
}
juce::var SystemRoute::decodeStatus(const juce::MemoryBlock& bytes, juce::String& error)
{
    juce::var root;
    if (juce::JSON::parse(juce::String::fromUTF8(static_cast<const char*>(bytes.getData()), int(bytes.getSize())), root).failed()
        || !root.isObject())
    { error = "Invalid status snapshot."; return {}; }
    const bool asioInput = root["sourceMode"].isString() && root["sourceMode"].toString() == "asio-input";
    bool hasInputFields = false;
    for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel", "asioInputLatencyKnown", "asioInputLatencyFrames", "asioInputPaddingFrames", "asioAcceptedInputFrames"})
        hasInputFields |= root.hasProperty(key);
    // Existing status records remain readable. The new identity cannot be
    // inferred from an empty MM endpoint or from optional native counters.
    if (asioInput || hasInputFields)
    {
        CLSID driver{};
        const auto id = root["asioDriverId"].toString();
        const auto exact = [&](const char* key, const juce::var& value) { return root[key].equalsWithSameType(value); };
        bool entryValid = exact("entryGate", juce::String());
        if (root.hasProperty("asioSystemEntry"))
        {
            const auto binding = root["asioSystemEntry"];
            entryValid = validAsioSystemEntry(binding) && asioSystemEntrySourceMode(binding) == "asio-input"
                && text(root["entryGate"], 200) && integer(root["outputRate"], audioSampleRates.front(), audioSampleRates.back())
                && juce::int64(root["outputRate"]) == juce::int64(binding["sampleRate"])
                && integer(root["actualPeriodFrames"], 0, 8192)
                && (int(root["actualPeriodFrames"]) == 0 || juce::int64(root["actualPeriodFrames"]) == juce::int64(binding["periodFrames"]))
                && root["asioDriverId"].isString() && id.equalsIgnoreCase(binding["asioDriverId"].toString());
            for (const auto* key : {"asioLeftChannel", "asioRightChannel", "asioInputLeftChannel", "asioInputRightChannel"})
                entryValid &= integer(root[key], 0, 4095) && juce::int64(root[key]) == juce::int64(binding[key]);
        }
        if (!asioInput || !exact("schema", "aura-system-route-v1") || !exact("outputBackend", "asio")
            || !exact("sourceId", juce::String()) || !exact("outputId", juce::String())
            || !exact("outputMode", "shared") || !exact("requestedOutputFormat", "auto")
            || !text(root["asioDriverId"], 38) || id.length() != 38 || !id.startsWithChar('{') || !id.endsWithChar('}')
            || FAILED(CLSIDFromString(id.toWideCharPointer(), &driver)) || IsEqualGUID(driver, GUID_NULL)
            || !integer(root["asioLeftChannel"], 0, 4095) || !integer(root["asioRightChannel"], 0, 4095)
            || int(root["asioLeftChannel"]) == int(root["asioRightChannel"])
            || !integer(root["asioInputLeftChannel"], 0, 4095) || !integer(root["asioInputRightChannel"], 0, 4095)
            || int(root["asioInputLeftChannel"]) == int(root["asioInputRightChannel"])
            || !root["asioInputLatencyKnown"].isBool() || !integer(root["asioInputLatencyFrames"], 0, UINT32_MAX)
            || !integer(root["asioInputPaddingFrames"], 0, transport::frames - 1)
            || !integer(root["asioAcceptedInputFrames"], 0, INT64_MAX) || !integer(root["prefillFrames"], 0, 0)
            || !exact("exclusiveInput", false) || !exact("stereoDownmix", false)
            || !exact("inputPcm24In32", false) || !integer(root["requestedInputSampleRate"], 0, 0)
            || !integer(root["inputPeriodFrames"], 0, 0) || !exact("highQualitySrc", false)
            || !exact("experimentalClockRate", false) || !exact("retainStartupReserve", false)
            || !exact("fixedSrcActive", false) || !exact("clockFrameUnit", "native-asio-input")
            || !exact("asioRecoveryGuardRequested", false) || !entryValid)
        { error = "Invalid same-provider ASIO input status."; return {}; }
    }
    return root;
}
bool SystemRoute::signalStop(const juce::File& statusFile, const juce::File& exe, juce::String& error)
{
    const auto root = readStatus(statusFile, error);
    if (error.isNotEmpty()) return false;
    if (root["schema"].toString() != "aura-system-route-v1" || !integer(root["ownerPid"], 1, MAXDWORD)
        || !root["ownerCreated"].isString() || !text(root["stopEvent"], 200) || !root["terminal"].isBool() || static_cast<bool>(root["terminal"]))
    { error = "Invalid or terminal route status."; return false; }
    const auto pid = static_cast<DWORD>(static_cast<juce::int64>(root["ownerPid"]));
    const auto name = root["stopEvent"].toString();
    const auto prefix = "Local\\AuraRouteStop-" + juce::String(pid) + "-";
    const auto suffix = name.substring(prefix.length());
    GUID guid{};
    bool guidSyntax = suffix.length() == 38 && suffix[0] == '{' && suffix[37] == '}';
    for (int i = 1; i < 37 && guidSyntax; ++i)
    {
        const auto c = suffix[i];
        if (i == 9 || i == 14 || i == 19 || i == 24) guidSyntax = c == '-';
        else guidSyntax = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }
    // CLSIDFromString also accepts ProgIDs. Check GUID syntax first, so the
    // cooperative stop path never performs ProgID/registry resolution.
    if (!name.startsWith(prefix) || !guidSyntax || FAILED(CLSIDFromString(suffix.toWideCharPointer(), &guid)) || IsEqualGUID(guid, GUID_NULL))
    { error = "Invalid owned stop-event identity."; return false; }
    OwnedHandle processHandle{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
    std::array<wchar_t, 32768> image{}; DWORD length = DWORD(image.size());
    const auto created = processHandle.h ? creationTime(processHandle.h) : 0;
    if (!processHandle.h || WaitForSingleObject(processHandle.h, 0) != WAIT_TIMEOUT || !created
        || juce::String(created) != root["ownerCreated"].toString()
        || !QueryFullProcessImageNameW(processHandle.h, 0, image.data(), &length))
    { error = "Route owner exited or does not match executable/creation identity."; return false; }
    OwnedExecutableIdentity executableIdentity(exe, image.data());
    if (!executableIdentity.matches())
    { error = "Route owner executable file identity mismatch or unavailable. " + executableIdentity.diagnostic(); return false; }
    OwnedHandle event{OpenEventW(EVENT_MODIFY_STATE, FALSE, name.toWideCharPointer())};
    if (!event.h || !SetEvent(event.h)) { error = "Owned stop event unavailable."; return false; }
    return true;
}
}
