#include "SystemRouteRenderedCapture.h"
#include <cmath>
#include <iterator>
#include <string_view>

namespace aura::test
{
namespace
{
constexpr auto armName = L"AURA_SYSTEM_ROUTE_PCM_DIAGNOSTIC";
constexpr auto token = L"arm-48k-512-input45-output01-32s";
uint64_t creation(HANDLE process) noexcept
{
    FILETIME born{}, end{}, kernel{}, user{};
    return GetProcessTimes(process, &born, &end, &kernel, &user)
        ? (uint64_t(born.dwHighDateTime) << 32) | born.dwLowDateTime : 0;
}
juce::var object() { return juce::var(new juce::DynamicObject()); }
}
bool SystemRouteRenderedCapture::requested(DWORD& error) noexcept
{
    error = ERROR_SUCCESS;
    wchar_t value[128]{};
    SetLastError(ERROR_SUCCESS);
    const auto count = GetEnvironmentVariableW(armName, value, DWORD(std::size(value)));
    if (!count && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return false;
    if (!count || count >= std::size(value) || std::wstring_view(value, count) != token)
    { error = ERROR_INVALID_PARAMETER; return false; }
    return true;
}
bool SystemRouteRenderedCapture::supported(const SystemRoute::Configuration& c) noexcept
{
    return c.audio.outputBackend == WasapiBackend::OutputBackend::asio && c.audio.asioCaptureInput
        && c.audio.asioInputLeftChannel == 4 && c.audio.asioInputRightChannel == 5
        && c.audio.asioLeftChannel == 0 && c.audio.asioRightChannel == 1
        && c.audio.outputRate == 48000 && c.audio.outputPeriodFrames == 512
        && c.audio.workerQuanta == 12 && !c.audio.integerDither
        // The normal control surface intentionally creates runSeconds=0 routes.
        // The diagnostic owner independently stops 32s after first geometry;
        // it must not rewrite the production configuration to get admission.
        && c.runSeconds <= 60;
}
DWORD SystemRouteRenderedCapture::write(const wchar_t* name, const juce::var& value) noexcept
{
    try
    {
        const auto text = juce::JSON::toString(value, false).toStdString();
        HANDLE file = CreateFileW((directory / name).c_str(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        DWORD written = 0, result = ERROR_SUCCESS;
        if (!WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr)) result = GetLastError();
        else if (written != text.size()) result = ERROR_WRITE_FAULT;
        else if (!FlushFileBuffers(file)) result = GetLastError();
        if (!CloseHandle(file) && !result) result = GetLastError();
        return result;
    }
    catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}
DWORD SystemRouteRenderedCapture::prepare(const SystemRoute::Configuration& config, const juce::File& status)
{
    if (capture || !directory.empty() || !supported(config)) return ERROR_INVALID_PARAMETER;
    directory = std::filesystem::path(status.getParentDirectory().getFullPathName().toWideCharPointer()) / L"native-render-pcm";
    if (!CreateDirectoryW(directory.c_str(), nullptr)) return GetLastError();
    capture = std::make_unique<AsioRenderedPcmCapture>(48000, 512, 32, 18, 18);
    if (!capture->available()) return capture->error();
    if (!capture->bind()) return ERROR_BUSY;
    auto v = object(); v.getDynamicObject()->setProperty("ownerPid", juce::int64(GetCurrentProcessId()));
    v.getDynamicObject()->setProperty("ownerCreated", juce::String(creation(GetCurrentProcess())));
    v.getDynamicObject()->setProperty("scope", "Actual SystemRoute observer; no default selection, entry grant or player from this helper.");
    return write(L"prepared.json", v);
}
bool SystemRouteRenderedCapture::poll(const juce::var& s, HANDLE entry, const transport::WorkerProcess& worker)
{
    if (!capture || finished) return error != ERROR_SUCCESS;
    const auto now = GetTickCount64();
    const auto phase = s["phase"].toString();
    const bool granted = entry && WaitForSingleObject(entry, 0) == WAIT_OBJECT_0;
    if (phase != previousPhase || granted != entryObserved)
    {
        auto v = object(); auto* o = v.getDynamicObject();
        o->setProperty("tick", juce::String(now)); o->setProperty("phase", phase);
        o->setProperty("entryEventObservedSignaled", granted); o->setProperty("route", s);
        const auto name = L"phase-" + std::to_wstring(marker++) + L".json";
        const auto saved = write(name.c_str(), v); if (!error) error = saved;
        previousPhase = phase; entryObserved = granted;
    }
    // Atomic first geometry is the sole live recorder observation. Every sample
    // and counter array is inspected/exported only after actual backend join.
    if (capture->nativeGeometryObserved())
    {
        if (!firstObservedAt) firstObservedAt = now;
        if (!capture->nativeGeometryMatches()) error = ERROR_INVALID_DATA;
    }
    const double energy = double(s["captureSignalEnergy"]);
    const double peak = double(s["renderSamplePeak"]);
    gateExceeded |= !std::isfinite(energy) || energy > 1.27771
        || (bool(s["renderPeakObserved"]) && (!bool(s["renderPeakValid"]) || !std::isfinite(peak) || peak > .001));
    elapsed |= firstObservedAt && now - firstObservedAt >= 32000;
    if (!ready && firstObservedAt && !error && !gateExceeded && !elapsed
        && bool(s["captureEverStarted"]) && bool(s["renderEverStarted"]))
    {
        const auto p = worker.snapshot();
        if (p.phase != transport::WorkerProcess::Phase::ready || p.sampleRate != 48000 || p.latencyFrames != 4354
            || int(s["outputClientRate"]) != 48000 || int(s["actualPeriodFrames"]) != 512
            || int(s["captureError"]) || int(s["renderError"])) error = ERROR_INVALID_DATA;
        else
        {
            HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, p.processId);
            bool member = false; const auto born = child ? creation(child) : 0;
            const bool owned = child && born && worker.queryJobMembership(child, member) == ERROR_SUCCESS
                && member && WaitForSingleObject(child, 0) == WAIT_TIMEOUT;
            if (child) CloseHandle(child);
            if (!owned) error = ERROR_INVALID_OWNER;
            else
            {
                auto v = object(); auto* o = v.getDynamicObject();
                o->setProperty("ownerPid", juce::int64(GetCurrentProcessId()));
                o->setProperty("ownerCreated", juce::String(creation(GetCurrentProcess())));
                o->setProperty("workerPid", juce::int64(p.processId)); o->setProperty("workerCreated", juce::String(born));
                o->setProperty("workerJobMember", member); o->setProperty("firstNativeObservedTick", juce::String(firstObservedAt));
                o->setProperty("tick", juce::String(now)); o->setProperty("remainingMonitorMs", int(32000 - (now - firstObservedAt)));
                o->setProperty("route", s); error = write(L"ready.json", v); ready = !error;
            }
        }
    }
    return error || gateExceeded || elapsed;
}
void SystemRouteRenderedCapture::finish(const juce::var& s) noexcept
{
    if (finished) return;
    finished = true;
    if (!capture) return;
    capture->unbind();
    const auto exported = capture->exportFiles(directory);
    try
    {
        auto v = object(); auto* o = v.getDynamicObject();
        o->setProperty("readyPublished", ready); o->setProperty("diagnosticError", juce::int64(error));
        o->setProperty("exportError", juce::int64(exported)); o->setProperty("peakOrEnergyGateExceeded", gateExceeded);
        o->setProperty("monitorElapsed", elapsed); o->setProperty("route", s);
        o->setProperty("claimLimit", "Inspect raw completeness and actual source/default/session phases independently; no automatic pass, original failure clearance or physical output proof.");
        write(L"observation-result.json", v);
    }
    catch (...) { /* Collector export error/metadata remains independently inspectable. */ }
}
SystemRouteRenderedCapture::~SystemRouteRenderedCapture() = default;
}
