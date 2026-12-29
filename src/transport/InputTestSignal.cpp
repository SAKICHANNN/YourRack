#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "InputTestSignal.h"
#include "InputTestTone.h"
#include "PcmCodec.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

#if JUCE_WINDOWS
#include <windows.h>
#include "WasapiFormat.h"
#include "WasapiRaw.h"
#include <mmdeviceapi.h>
#include <wrl/client.h>
#endif

namespace aura
{
namespace
{
constexpr uint32_t signalSeconds = 3, frequencyHz = transport::inputTestToneHz;
constexpr uint32_t leadSilenceSeconds = 1;
constexpr double amplitude = 0.001; // -60 dBFS; deliberately independent of WasapiSignal's default.
constexpr int cancelledExit = 2, argumentExit = 64, nativeExit = 65, formatExit = 66, deadlineExit = 67;
constexpr int stereoRequiredExit = 68;
constexpr uint64_t noCancellation = std::numeric_limits<uint64_t>::max();
using Pattern = InputTestSignal::Pattern;
using Side = InputTestSignal::Side;
bool speakerPattern(Pattern pattern) noexcept
{
    return pattern == Pattern::speaker || pattern == Pattern::speakerRaw;
}

bool decimal(const juce::String& text, uint64_t maximum, uint64_t& value) noexcept
{
    value = 0;
    if (text.isEmpty() || text.length() > 20 || text[0] == '0') return false;
    for (const auto c : text)
    {
        if (c < '0' || c > '9' || value > (maximum - uint64_t(c - '0')) / 10) return false;
        value = value * 10 + uint64_t(c - '0');
    }
    return value != 0;
}
bool endpointArgument(const juce::String& text) noexcept
{
    if (text.isEmpty() || text.length() > 4096) return false;
    for (const auto c : text) if (c < 32 || c == 127) return false;
    return true;
}
bool stopEventArgument(const juce::String& text, uint32_t routePid)
{
    const auto prefix = "Local\\AuraInputTestStop-" + juce::String(routePid) + "-";
    if (!text.startsWith(prefix) || text.length() != prefix.length() + 32) return false;
    for (int n = prefix.length(); n < text.length(); ++n)
    {
        const auto c = text[n];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
struct Arguments
{
    juce::String endpoint, stopEvent;
    uint32_t routePid = 0;
    uint64_t routeCreated = 0;
    Pattern pattern = Pattern::both;
};
bool arguments(const juce::StringArray& args, Arguments& parsed)
{
    uint64_t pid = 0, created = 0;
    Pattern pattern = Pattern::both;
    if (args.size() == 6)
    {
        if (args[5] == "--left-then-right") pattern = Pattern::leftThenRight;
        else if (args[5] == "--speaker") pattern = Pattern::speaker;
        else if (args[5] == "--speaker-raw") pattern = Pattern::speakerRaw;
        else return false;
    }
    else if (args.size() != 5) return false;
    if (args[0] != "--input-test-signal" || !endpointArgument(args[1])
        || !decimal(args[2], UINT32_MAX, pid) || !decimal(args[3], UINT64_MAX, created)
        || !stopEventArgument(args[4], static_cast<uint32_t>(pid))) return false;
    parsed = {args[1], args[4], static_cast<uint32_t>(pid), created, pattern};
    return true;
}
uint64_t fadeFrames(uint32_t rate) noexcept
{
    return std::max<uint64_t>(2, static_cast<uint64_t>(std::llround(double(rate) * 0.020)));
}
float segmentSample(uint64_t frame, uint32_t rate, uint64_t start, uint64_t end, uint64_t cancellation) noexcept
{
    if (!rate || frame < start || frame >= end || cancellation <= start) return 0;
    const auto toneFrame = frame - start, fade = fadeFrames(rate);
    double envelope = std::min({1.0, double(toneFrame) / double(fade), double(end - 1 - frame) / double(fade)});
    if (cancellation != noCancellation && frame >= cancellation)
    {
        const auto distance = frame - cancellation;
        if (distance >= fade - 1) return 0;
        envelope *= 1.0 - double(distance) / double(fade - 1);
    }
    return static_cast<float>(amplitude * envelope
        * std::sin(2.0 * std::numbers::pi * double(frequencyHz) * double(toneFrame) / double(rate)));
}
float signalSample(uint64_t frame, uint32_t rate, uint64_t cancellation = noCancellation) noexcept
{
    const auto lead = uint64_t(rate) * leadSilenceSeconds;
    return segmentSample(frame, rate, lead, lead + uint64_t(rate) * signalSeconds, cancellation);
}
struct StereoTiming
{
    explicit StereoTiming(uint64_t rate) noexcept
        : lead(rate * leadSilenceSeconds), leftEnd(lead + rate * 5 / 4),
          rightStart(lead + rate * 7 / 4), end(lead + rate * signalSeconds) {}
    uint64_t lead, leftEnd, rightStart, end;
    Side side(uint64_t frame) const noexcept
    {
        if (frame >= lead && frame < leftEnd) return Side::left;
        if (frame >= rightStart && frame < end) return Side::right;
        return Side::quiet;
    }
};
// Position units belong to this stream, not necessarily to the sample rate.
// Never show audio still queued, nor replay a stale indication after a jump.
uint64_t displayPosition(uint64_t previous, uint64_t consumed, uint32_t rate,
                         uint64_t position, uint64_t frequency) noexcept
{
    if (!frequency) return consumed;
    const double played = double(position) * rate / double(frequency);
    if (played >= double(consumed) || played + rate * .5 < double(consumed)) return consumed;
    return std::max(previous, uint64_t(played));
}
std::array<float, 2> stereoSample(uint64_t frame, uint32_t rate, Pattern pattern, uint64_t cancellation = noCancellation) noexcept
{
    if (pattern == Pattern::both)
    {
        const auto sample = signalSample(frame, rate, cancellation);
        return {sample, sample};
    }
    const StereoTiming timing(rate);
    return {segmentSample(frame, rate, timing.lead, timing.leftEnd, cancellation),
            segmentSample(frame, rate, timing.rightStart, timing.end, cancellation)};
}

#if JUCE_WINDOWS
using Microsoft::WRL::ComPtr;
struct Handle
{
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE handle) noexcept : value(handle) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
uint64_t creationTime(HANDLE process) noexcept
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
std::wstring quote(const juce::String& argument)
{
    std::wstring result = L"\""; size_t slashes = 0;
    for (const wchar_t c : std::wstring(argument.toWideCharPointer()))
    {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        result += c; slashes = 0;
    }
    result.append(slashes * 2, L'\\'); result += L'"'; return result;
}
struct Failure { int code; };
void check(HRESULT result) { if (FAILED(result)) throw Failure{nativeExit}; }
bool requestedStop(HANDLE stop, HANDLE route)
{
    const auto stopped = WaitForSingleObject(stop, 0), exited = WaitForSingleObject(route, 0);
    if (stopped == WAIT_FAILED || exited == WAIT_FAILED) throw Failure{nativeExit};
    return stopped == WAIT_OBJECT_0 || exited == WAIT_OBJECT_0;
}
struct Apartment
{
    HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};
struct Wave
{
    WAVEFORMATEX* value = nullptr;
    ~Wave() { CoTaskMemFree(value); }
};
// PcmCodec's output is deliberately stereo-only. For a native mono mix, use
// its exact same quantizer with duplicated planar input, then copy one sample
// per encoded stereo frame. This does not reinterpret a stereo device as mono.
bool sourceFormat(const WAVEFORMATEX* wave, PcmCodec::Format& encoded, bool& mono) noexcept
{
    if (!wave) return false;
    mono = wave->nChannels == 1;
    if (!mono) return wave->nChannels == 2 && decodeWaveFormat(wave, encoded);
    if (wave->nAvgBytesPerSec != uint64_t(wave->nSamplesPerSec) * wave->nBlockAlign
        || wave->nBlockAlign != wave->wBitsPerSample / 8) return false;
    PcmCodec::Format format{wave->nSamplesPerSec, 2, wave->wBitsPerSample,
        wave->wBitsPerSample, uint16_t(wave->nBlockAlign * 2), PcmCodec::Type::signedInteger, 3};
    if (wave->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        if (wave->cbSize != 22) return false;
        const auto& ext = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wave);
        const auto mask = ext.dwChannelMask;
        if (mask && ((mask & (mask - 1)) || (mask & ~uint32_t(0x3ffff)))) return false;
        format.validBits = ext.Samples.wValidBitsPerSample;
        if (IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) format.type = PcmCodec::Type::float32;
        else if (!IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) return false;
    }
    else
    {
        if (wave->cbSize != 0) return false;
        if (wave->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) format.type = PcmCodec::Type::float32;
        else if (wave->wFormatTag != WAVE_FORMAT_PCM) return false;
    }
    PcmCodec validator;
    if (!validator.prepare(format)) return false;
    encoded = format; return true;
}
int stream(const Arguments& args)
{
    // Retained handles avoid PID reuse; no route mutation or termination occurs.
    Handle route(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, args.routePid));
    Handle stop(OpenEventW(SYNCHRONIZE, FALSE, args.stopEvent.toWideCharPointer()));
    if (!route.value || !stop.value || creationTime(route.value) != args.routeCreated) return nativeExit;
    Handle leftLamp, rightLamp;
    const bool speaker = speakerPattern(args.pattern);
    if (speaker)
    {
        leftLamp.value = OpenEventW(EVENT_MODIFY_STATE, FALSE, (args.stopEvent + "-L").toWideCharPointer());
        rightLamp.value = OpenEventW(EVENT_MODIFY_STATE, FALSE, (args.stopEvent + "-R").toWideCharPointer());
        if (!leftLamp.value || !rightLamp.value) return nativeExit;
    }
    if (requestedStop(stop.value, route.value)) return cancelledExit;
    Apartment apartment; check(apartment.result);
    ComPtr<IMMDeviceEnumerator> enumerator;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)));
    ComPtr<IMMDevice> device;
    check(enumerator->GetDevice(args.endpoint.toWideCharPointer(), &device));
    LPWSTR resolved = nullptr;
    check(device->GetId(&resolved));
    const bool exact = resolved && std::wcscmp(resolved, args.endpoint.toWideCharPointer()) == 0;
    CoTaskMemFree(resolved);
    if (!exact) return nativeExit;
    DWORD deviceState = 0; check(device->GetState(&deviceState));
    ComPtr<IMMEndpoint> endpoint; check(device.As(&endpoint));
    EDataFlow flow = eAll; check(endpoint->GetDataFlow(&flow));
    if (deviceState != DEVICE_STATE_ACTIVE || flow != eRender) return nativeExit;
    if (requestedStop(stop.value, route.value)) return cancelledExit;
    ComPtr<IAudioClient> client;
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())));
    if (args.pattern == Pattern::speakerRaw) check(configureRawOutput(*client.Get(), false, true));
    Wave mix; check(client->GetMixFormat(&mix.value));
    PcmCodec::Format format; bool mono = false;
    if (!sourceFormat(mix.value, format, mono) || frequencyHz * 2 >= format.sampleRate) return formatExit;
    if (mono && args.pattern != Pattern::both) return stereoRequiredExit;
    if (requestedStop(stop.value, route.value)) return cancelledExit;
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                             0, 0, mix.value, nullptr));
    Handle audioEvent(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!audioEvent.value) return nativeExit;
    check(client->SetEventHandle(audioEvent.value));
    UINT32 bufferFrames = 0; check(client->GetBufferSize(&bufferFrames));
    if (!bufferFrames || bufferFrames > format.sampleRate) return formatExit;
    PcmCodec codec;
    if (!codec.prepare(format, PcmCodec::Dither::off, 1, bufferFrames)) return formatExit;
    std::vector<float> left(bufferFrames), right(bufferFrames);
    std::vector<std::byte> monoScratch(mono ? size_t(bufferFrames) * format.blockAlign : 0);
    ComPtr<IAudioRenderClient> render; check(client->GetService(IID_PPV_ARGS(&render)));
    ComPtr<IAudioClock> clock;
    UINT64 clockFrequency = 0;
    if (speaker && SUCCEEDED(client->GetService(IID_PPV_ARGS(&clock))) && clock
        && clock->GetFrequency(&clockFrequency) != S_OK) clockFrequency = 0;
    struct StopOnExit
    {
        IAudioClient* client; bool running = false;
        ~StopOnExit() { if (running) client->Stop(); }
    } stopClient{client.Get()};
    // Leave the render client running briefly after the right fade. A shared
    // buffer being empty doesn't guarantee that its tail reached the device.
    const uint64_t totalFrames = uint64_t(format.sampleRate) * (leadSilenceSeconds + signalSeconds)
        + (speaker ? format.sampleRate / 4 : 0);
    uint64_t displayed = 0;
    const uint64_t leadFrames = uint64_t(format.sampleRate) * leadSilenceSeconds;
    const StereoTiming timing(format.sampleRate);
    auto lit = Side::quiet;
    uint64_t submitted = 0, finishAt = totalFrames, cancelAt = noCancellation;
    bool cancelled = false;
    auto submit = [&](UINT32 count)
    {
        if (submitted + count <= leadFrames || cancelAt <= leadFrames || submitted >= timing.end)
        {
            // The engine knows the lead-in is silent, including while the
            // render client starts. A packet crossing into the tone still
            // carries its full PCM so the fade starts on the right frame.
            BYTE* bytes = nullptr;
            check(render->GetBuffer(count, &bytes));
            // Make the payload agree with SILENT even on the first shared
            // packet. Both supported encodings use zero bytes for silence.
            // Use the device stride here, not the stereo scratch stride.
            std::memset(bytes, 0, size_t(count) * mix.value->nBlockAlign);
            check(render->ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT));
            submitted += count;
            return;
        }
        for (UINT32 n = 0; n < count; ++n)
        {
            const auto samples = stereoSample(submitted + n, format.sampleRate, args.pattern, cancelAt);
            left[n] = samples[0];
            right[n] = samples[1];
        }
        BYTE* bytes = nullptr; check(render->GetBuffer(count, &bytes));
        const auto destinationBytes = size_t(count) * mix.value->nBlockAlign;
        auto packed = mono ? std::span<std::byte>(monoScratch.data(), size_t(count) * format.blockAlign)
                           : std::span<std::byte>(reinterpret_cast<std::byte*>(bytes), destinationBytes);
        const bool encoded = codec.encode(std::span<const float>(left.data(), count),
                                           std::span<const float>(right.data(), count), packed);
        if (encoded && mono)
            for (UINT32 n = 0; n < count; ++n)
                std::memcpy(bytes + size_t(n) * mix.value->nBlockAlign,
                            monoScratch.data() + size_t(n) * format.blockAlign, mix.value->nBlockAlign);
        const auto released = render->ReleaseBuffer(count, encoded ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
        check(released);
        if (!encoded) throw Failure{nativeExit};
        submitted += count;
    };
    if (requestedStop(stop.value, route.value)) return cancelledExit;
    submit(static_cast<UINT32>(std::min<uint64_t>(bufferFrames, totalFrames)));
    if (requestedStop(stop.value, route.value)) return cancelledExit; // Prefill has not played.
    check(client->Start()); stopClient.running = true;
    const auto deadline = GetTickCount64() + 8000;
    uint64_t cancelDeadline = 0;
    for (unsigned iterations = 0; ; ++iterations)
    {
        const auto now = GetTickCount64();
        if (now >= deadline || (cancelDeadline && now >= cancelDeadline) || iterations >= 20000)
            throw Failure{deadlineExit};
        if (!cancelled && requestedStop(stop.value, route.value))
        {
            cancelled = true; cancelAt = submitted;
            finishAt = std::min(totalFrames, submitted + fadeFrames(format.sampleRate));
            cancelDeadline = now + 2000;
        }
        UINT32 padding = 0; check(client->GetCurrentPadding(&padding));
        if (padding > bufferFrames || padding > submitted) throw Failure{nativeExit};
        if (speaker)
        {
            UINT64 position = 0;
            const auto valid = clockFrequency && clock->GetPosition(&position, nullptr) == S_OK;
            displayed = displayPosition(displayed, submitted - padding, format.sampleRate,
                                        position, valid ? clockFrequency : 0);
            const auto side = cancelled ? Side::quiet : timing.side(displayed);
            if (lit != side)
            {
                if (lit == Side::left) ResetEvent(leftLamp.value);
                if (lit == Side::right) ResetEvent(rightLamp.value);
                if (side == Side::left) SetEvent(leftLamp.value);
                if (side == Side::right) SetEvent(rightLamp.value);
                lit = side;
            }
        }
        if (submitted == finishAt && padding == 0) break;
        if (submitted < finishAt)
        {
            const auto count = static_cast<UINT32>(std::min<uint64_t>(bufferFrames - padding, finishAt - submitted));
            if (count) submit(count);
        }
        const HANDLE watches[]{audioEvent.value, stop.value, route.value};
        // Once cancelled, its manual-reset event must not make this a busy loop.
        const auto waited = WaitForMultipleObjects(cancelled ? 1 : 3, watches, FALSE, 100);
        if (waited == WAIT_FAILED || (waited != WAIT_TIMEOUT && waited >= WAIT_OBJECT_0 + (cancelled ? 1u : 3u)))
            throw Failure{nativeExit};
    }
    check(client->Stop()); stopClient.running = false;
    return cancelled ? cancelledExit : 0;
}
#endif
}

struct InputTestSignal::State
{
    Snapshot snapshot;
#if JUCE_WINDOWS
    HANDLE process = nullptr, job = nullptr, stop = nullptr, route = nullptr;
    Handle leftLamp, rightLamp;
    bool assigned = false, stopRequested = false, forceIssued = false;
    DWORD signalError = ERROR_SUCCESS;
    uint64_t launchedAt = 0, stopAt = 0;
    void closeOwned(bool abortChild) noexcept
    {
        // The only direct process termination is a never-resumed own child
        // whose private-job assignment failed. No route/foreign process target.
        if (abortChild && process && !assigned) TerminateProcess(process, 99);
        if (job) { CloseHandle(job); job = nullptr; }
        if (process) { CloseHandle(process); process = nullptr; }
        if (stop) { CloseHandle(stop); stop = nullptr; }
        if (leftLamp.value) { CloseHandle(leftLamp.value); leftLamp.value = nullptr; }
        if (rightLamp.value) { CloseHandle(rightLamp.value); rightLamp.value = nullptr; }
        if (route) { CloseHandle(route); route = nullptr; }
        assigned = false;
    }
    ~State() { closeOwned(true); }
#endif
};
InputTestSignal::InputTestSignal() = default;
InputTestSignal::~InputTestSignal()
{
    requestStop(); // Private job close is the non-waiting final fallback.
}
bool InputTestSignal::active() const noexcept { return state && state->snapshot.active; }
bool InputTestSignal::start(const juce::File& sameApp, const juce::String& exactRenderId,
                            uint32_t routePid, uint64_t routeCreated, Pattern pattern)
try
{
    if (active()) return false;
    state = std::make_unique<State>();
    auto& owner = *state;
    auto fail = [&](const juce::String& error)
    {
        owner.snapshot.error = error;
#if JUCE_WINDOWS
        if (owner.process)
        {
            // Even failed bootstrap retains its exact native process handle
            // until poll observes termination. An unassigned child has never
            // been resumed; an assigned child is contained by our own job.
            owner.snapshot.active = true; owner.snapshot.finished = false;
            owner.stopRequested = owner.forceIssued = true;
            owner.stopAt = GetTickCount64();
            if (owner.assigned) TerminateJobObject(owner.job, 99);
            else TerminateProcess(owner.process, 99);
            return false;
        }
        owner.closeOwned(false);
#endif
        owner.snapshot.active = false; owner.snapshot.finished = true;
        return false;
    };
#if JUCE_WINDOWS
    if (!endpointArgument(exactRenderId) || !routePid || !routeCreated || !sameApp.existsAsFile()
        || sameApp != juce::File::getSpecialLocation(juce::File::currentExecutableFile))
        return fail("Input test target or same-application identity is invalid.");
    owner.route = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, routePid);
    if (!owner.route || creationTime(owner.route) != routeCreated || WaitForSingleObject(owner.route, 0) != WAIT_TIMEOUT)
        return fail("The confirmed listening route is no longer running.");
    const auto eventName = "Local\\AuraInputTestStop-" + juce::String(routePid) + "-"
        + juce::Uuid().toString().removeCharacters("-");
    SetLastError(ERROR_SUCCESS);
    owner.stop = CreateEventW(nullptr, TRUE, FALSE, eventName.toWideCharPointer());
    const auto eventError = GetLastError();
    if (!owner.stop || eventError == ERROR_ALREADY_EXISTS) return fail("Could not create a private input-test stop event.");
    if (speakerPattern(pattern))
    {
        const auto createLamp = [&](Handle& lamp, const char* suffix)
        {
            const auto name = eventName + suffix;
            SetLastError(ERROR_SUCCESS);
            lamp.value = CreateEventW(nullptr, TRUE, FALSE, name.toWideCharPointer());
            return lamp.value && GetLastError() != ERROR_ALREADY_EXISTS;
        };
        if (!createLamp(owner.leftLamp, "-L") || !createLamp(owner.rightLamp, "-R"))
            return fail("Could not create the private speaker indicators.");
    }
    owner.job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!owner.job || !SetInformationJobObject(owner.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail("Could not create the private input-test job.");
    auto command = quote(sameApp.getFullPathName()) + L" --input-test-signal " + quote(exactRenderId)
        + L" " + std::to_wstring(routePid) + L" " + std::to_wstring(routeCreated) + L" " + quote(eventName);
    if (pattern == Pattern::leftThenRight) command += L" --left-then-right";
    if (pattern == Pattern::speaker) command += L" --speaker";
    if (pattern == Pattern::speakerRaw) command += L" --speaker-raw";
    if (command.size() >= 32767) return fail("Input-test command exceeds the Windows limit.");
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(sameApp.getFullPathName().toWideCharPointer(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &child))
        return fail("Could not start the same-application input-test child.");
    owner.process = child.hProcess; owner.snapshot.processId = child.dwProcessId;
    owner.launchedAt = GetTickCount64(); owner.snapshot.active = true;
    owner.assigned = AssignProcessToJobObject(owner.job, owner.process) != FALSE;
    const bool resumed = owner.assigned && ResumeThread(child.hThread) != static_cast<DWORD>(-1);
    CloseHandle(child.hThread);
    if (!resumed) return fail("Could not contain and resume the input-test child.");
    return true;
#else
    juce::ignoreUnused(sameApp, exactRenderId, routePid, routeCreated, pattern);
    return fail("The native input test signal is available only on Windows.");
#endif
}
catch (...)
{
    if (state)
    {
#if JUCE_WINDOWS
        if (state->process)
        {
            state->snapshot.active = true; state->snapshot.finished = false;
            state->stopRequested = state->forceIssued = true; state->stopAt = GetTickCount64();
            if (state->assigned) TerminateJobObject(state->job, 99);
            else TerminateProcess(state->process, 99);
        }
        else
        {
            state->closeOwned(false); state->snapshot.active = false; state->snapshot.finished = true;
        }
#else
        state->snapshot.finished = true;
#endif
        try { state->snapshot.error = "Could not prepare the private input-test source."; }
        catch (...) {} // Native ownership must survive even an allocation failure.
    }
    return false;
}
void InputTestSignal::requestStop() noexcept
{
#if JUCE_WINDOWS
    if (!active()) return;
    if (!state->stopRequested) { state->stopRequested = true; state->stopAt = GetTickCount64(); }
    if (state->stop && !SetEvent(state->stop) && !state->signalError) state->signalError = GetLastError();
#endif
}
InputTestSignal::Snapshot InputTestSignal::poll()
{
    if (!state) return {};
#if JUCE_WINDOWS
    auto& owner = *state;
    if (owner.snapshot.active)
    {
        const auto status = WaitForSingleObject(owner.process, 0);
        owner.snapshot.side = Side::quiet;
        if (status == WAIT_TIMEOUT && owner.leftLamp.value && owner.rightLamp.value && !owner.stopRequested)
        {
            const HANDLE lamps[]{owner.leftLamp.value, owner.rightLamp.value};
            const auto on = WaitForMultipleObjects(2, lamps, FALSE, 0);
            if (on == WAIT_OBJECT_0) owner.snapshot.side = Side::left;
            if (on == WAIT_OBJECT_0 + 1) owner.snapshot.side = Side::right;
        }
        if (status == WAIT_OBJECT_0)
        {
            DWORD code = 0;
            owner.snapshot.exitCodeValid = GetExitCodeProcess(owner.process, &code) != FALSE;
            owner.snapshot.exitCode = code;
            owner.snapshot.cancelled = owner.snapshot.exitCodeValid && code == cancelledExit;
            owner.snapshot.active = false; owner.snapshot.finished = true;
            if (!owner.snapshot.exitCodeValid) owner.snapshot.error = "Could not read the input-test child exit code.";
            else if (code != 0 && code != cancelledExit && owner.snapshot.error.isEmpty())
                owner.snapshot.error = code == stereoRequiredExit ? juce::String::fromUTF8("左右声道测试需要立体声播放入口。")
                    : "Input test signal failed (native exit " + juce::String(code) + ").";
            if (owner.signalError && owner.snapshot.error.isEmpty()) owner.snapshot.error = "The input-test stop event could not be signalled.";
            owner.closeOwned(false);
        }
        else
        {
            if (status != WAIT_TIMEOUT)
            { owner.snapshot.error = "The retained input-test process could not be queried."; requestStop(); }
            if (WaitForSingleObject(owner.route, 0) != WAIT_TIMEOUT) requestStop();
            const auto now = GetTickCount64();
            if (!owner.forceIssued && (now - owner.launchedAt >= 10000
                || (owner.stopRequested && now - owner.stopAt >= 2500)))
            {
                owner.forceIssued = true;
                owner.snapshot.error = "The input-test child exceeded its bounded cleanup time.";
                // Exact own private job; retain its process handle until a later
                // zero-time poll observes termination. Never wait on the UI.
                if (!TerminateJobObject(owner.job, 99)) owner.snapshot.error = "Could not terminate the private input-test job.";
            }
        }
    }
#endif
    return state->snapshot;
}
int runInputTestSignal(const juce::StringArray& fullArgs)
{
    try
    {
        Arguments parsed;
        if (!arguments(fullArgs, parsed)) return argumentExit;
#if JUCE_WINDOWS
        return stream(parsed);
#else
        return nativeExit;
#endif
    }
#if JUCE_WINDOWS
    catch (const Failure& error) { return error.code; }
#endif
    catch (...) { return nativeExit; }
}
juce::var inputTestSignalOfflineChecks()
{
    auto* result = new juce::DynamicObject;
    juce::Array<juce::var> checks;
    int passed = 0, failed = 0;
    auto record = [&](const juce::String& name, bool okay)
    {
        auto* entry = new juce::DynamicObject;
        entry->setProperty("name", name); entry->setProperty("passed", okay);
        checks.add(juce::var(entry)); if (okay) ++passed; else ++failed;
    };
    const auto renderedToneFrames = [](uint32_t frequency, float peak, bool captureMatched)
    {
        constexpr uint32_t rate = 48000, frames = 480;
        const PcmCodec::Format format{rate, 2, 16, 16, 4, PcmCodec::Type::signedInteger};
        PcmCodec encoder;
        if (!encoder.prepare(format)) return uint64_t{0};
        transport::RenderTestToneDetector detector;
        detector.prepare(format);
        std::array<float, frames> left{}, right{};
        std::array<std::byte, frames * 4> encoded{};
        uint64_t matched = 0;
        for (uint32_t first = 0; first < rate / 2; first += frames)
        {
            for (uint32_t i = 0; i < frames; ++i)
                left[i] = right[i] = float(peak * std::sin(2 * std::numbers::pi * frequency * (first + i) / rate));
            if (!encoder.encode(left, right, encoded)) return uint64_t{0};
            matched += detector.stage(encoded, frames, captureMatched ? rate / 4 : 0).frames;
        }
        return matched;
    };
    record("WASAPI output tone requires a capture match and matching encoded samples",
        renderedToneFrames(frequencyHz, .01f, true) == 24000
        && renderedToneFrames(2039, .01f, true) == 0 && renderedToneFrames(frequencyHz, .01f, false) == 0);
    record("sub-LSB test tone is absent from actual encoded 16-bit output",
        renderedToneFrames(frequencyHz, 1e-6f, true) == 0);
    for (const uint32_t rate : {8000u, 44100u, 48000u, 96000u, 192000u, 384000u})
    {
        const uint64_t lead = rate, total = uint64_t(rate) * signalSeconds, cancel = lead + rate / 2, fade = fadeFrames(rate);
        double peak = 0, expectedError = 0; bool finite = true, cancelSilent = true, leadSilent = true;
        for (uint64_t frame = 0; frame < lead; ++frame) leadSilent &= signalSample(frame, rate) == 0;
        for (uint64_t frame = 0; frame < total; ++frame)
        {
            const float value = signalSample(lead + frame, rate);
            peak = std::max(peak, std::abs(double(value))); finite = finite && std::isfinite(value);
            const double envelope = std::min({1.0, double(frame) / double(fade), double(total - 1 - frame) / double(fade)});
            const double expected = amplitude * envelope * std::sin(2.0 * std::numbers::pi * frequencyHz * double(frame) / rate);
            expectedError = std::max(expectedError, std::abs(double(value) - expected));
            if (lead + frame >= cancel + fade - 1 && signalSample(lead + frame, rate, cancel) != 0) cancelSilent = false;
        }
        const auto suffix = "@" + juce::String(rate);
        record("fixed-3s-997Hz-minus60dBFS" + suffix, finite && peak > 0.00099 && peak <= 0.0010000001 && expectedError < 6e-11);
        record("silent-lead-and-20ms-zero-edges" + suffix, leadSilent && signalSample(lead, rate) == 0
            && signalSample(lead + total - 1, rate) == 0 && signalSample(lead + total, rate) == 0
            && signalSample(lead + 1, rate, lead - 1) == 0 && fade == uint64_t(std::llround(rate * .020)));
        record("cancel-continuity-and-zero-tail" + suffix, cancelSilent
            && signalSample(cancel, rate, cancel) == signalSample(cancel, rate));
        const auto leftEnd = lead + uint64_t(rate) * 5 / 4, rightStart = lead + uint64_t(rate) * 7 / 4;
        const StereoTiming display(rate);
        record("speaker indicator uses the stream clock and tolerates invalid or stale positions" + suffix,
            displayPosition(0, rate + 20, rate, 10000000, 10000000) == rate
            && displayPosition(0, rate, rate, 0, 0) == rate
            && displayPosition(0, rate, rate, 5, 10000000) == rate
            && displayPosition(0, rate, rate, UINT64_MAX, 1) == rate
            && displayPosition(rate + 1, rate + 20, rate, 10000000, 10000000) == rate + 1);
        record("speaker lamps follow consumed frames including the centre pause" + suffix,
            display.side(lead - 1) == Side::quiet && display.side(lead) == Side::left
            && display.side(leftEnd - 1) == Side::left && display.side(leftEnd) == Side::quiet
            && display.side(rightStart - 1) == Side::quiet && display.side(rightStart) == Side::right
            && display.side(lead + total - 1) == Side::right && display.side(lead + total) == Side::quiet);
        const std::array<float, 2> silent{};
        double leftPeak = 0, rightPeak = 0;
        bool isolated = true, cancelledInGap = true;
        for (auto frame = lead; frame < lead + total; ++frame)
        {
            const auto sample = stereoSample(frame, rate, Pattern::leftThenRight);
            if (frame < leftEnd) { isolated &= sample[1] == 0; leftPeak = std::max(leftPeak, std::abs(double(sample[0]))); }
            else if (frame < rightStart) isolated &= sample == silent;
            else
            {
                isolated &= sample[0] == 0;
                rightPeak = std::max(rightPeak, std::abs(double(sample[1])));
                cancelledInGap &= stereoSample(frame, rate, Pattern::leftThenRight, leftEnd) == silent;
            }
        }
        record("left then silence then right, with bounded fades and amplitude" + suffix,
            isolated && stereoSample(lead - 1, rate, Pattern::leftThenRight) == silent
            && stereoSample(leftEnd - 1, rate, Pattern::leftThenRight) == silent
            && stereoSample(rightStart, rate, Pattern::leftThenRight) == silent
            && stereoSample(lead + total - 1, rate, Pattern::leftThenRight) == silent
            && leftPeak > .00099 && leftPeak <= .0010000001 && rightPeak > .00099 && rightPeak <= .0010000001);
        record("cancelling the left segment or pause cannot start the right segment" + suffix, cancelledInGap
            && stereoSample(cancel, rate, Pattern::leftThenRight, cancel) == stereoSample(cancel, rate, Pattern::leftThenRight)
            && stereoSample(cancel + fade, rate, Pattern::leftThenRight, cancel) == silent
            && stereoSample(rightStart + rate / 2, rate, Pattern::leftThenRight, cancel) == silent);
        const auto matchedFrames = [&](uint32_t frequency)
        {
            transport::InputTestToneDetector detector;
            detector.prepare(rate);
            std::array<float, 257> left{}, right{};
            const float* channels[]{left.data(), right.data()};
            uint64_t matched = 0;
            for (uint32_t first = 0; first < rate / 2; first += uint32_t(left.size()))
            {
                const auto count = std::min(uint32_t(left.size()), rate / 2 - first);
                double energy = 0;
                for (uint32_t i = 0; i < count; ++i)
                {
                    left[i] = float(amplitude * std::sin(2 * std::numbers::pi * frequency * (first + i) / rate));
                    right[i] = -left[i];
                    energy += 2 * double(left[i]) * left[i];
                }
                matched += detector.measure(channels, count, energy, true).frames;
            }
            return matched;
        };
        record("test-frequency-distinguishes-nearby-tone" + suffix,
            matchedFrames(frequencyHz) == 2 * (rate / 4) && matchedFrames(1000) == 0);
        const auto isolatedEnds = [&](bool swap, bool duplicate)
        {
            transport::InputTestToneDetector detector;
            detector.prepare(rate);
            std::array<float, 257> left{}, right{};
            const float* channels[]{left.data(), right.data()};
            std::array<uint64_t, 2> ends{};
            for (uint64_t first = 0; first < lead + total; first += left.size())
            {
                const auto count = uint32_t(std::min<uint64_t>(left.size(), lead + total - first));
                double energy = 0;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const auto sample = stereoSample(first + i, rate, Pattern::leftThenRight);
                    left[i] = sample[swap ? 1 : 0];
                    right[i] = duplicate ? left[i] : sample[swap ? 0 : 1];
                    energy += double(left[i]) * left[i] + double(right[i]) * right[i];
                }
                const auto match = detector.measure(channels, count, energy, energy > 0);
                for (size_t side = 0; side < ends.size(); ++side)
                    if (match.isolatedEnd[side]) ends[side] = match.isolatedEnd[side];
            }
            return ends;
        };
        const auto normal = isolatedEnds(false, false);
        const auto swapped = isolatedEnds(true, false);
        record("observed isolated channel windows follow the real waveform and reject a duplicated channel" + suffix,
            normal[0] > lead && normal[1] > normal[0] && normal[1] - normal[0] >= uint64_t(rate) * 11 / 8
            && normal[1] - normal[0] <= uint64_t(rate) * 17 / 8
            && swapped[0] == normal[1] && swapped[1] == normal[0]
            && isolatedEnds(false, true) == std::array<uint64_t, 2>{});
    }
    const juce::String event = "Local\\AuraInputTestStop-42-0123456789abcdef0123456789abcdef";
    juce::StringArray valid{"--input-test-signal", "{exact-render-id}", "42", "123456789"}; valid.add(event);
    Arguments parsed;
    record("strict-valid-arguments", arguments(valid, parsed) && parsed.routePid == 42 && parsed.routeCreated == 123456789
        && parsed.pattern == Pattern::both);
    auto alternate = valid; alternate.add("--left-then-right");
    record("optional channel-check flag selects exactly one alternate pattern", arguments(alternate, parsed)
        && parsed.pattern == Pattern::leftThenRight);
    auto speaker = valid; speaker.add("--speaker");
    auto raw = valid; raw.add("--speaker-raw");
    auto ambiguous = alternate; ambiguous.add("--speaker-raw");
    record("speaker playback and RAW are distinct from input measurement",
        arguments(speaker, parsed) && parsed.pattern == Pattern::speaker
        && arguments(raw, parsed) && parsed.pattern == Pattern::speakerRaw && !arguments(ambiguous, parsed)
        && !speakerPattern(Pattern::leftThenRight) && !speakerPattern(Pattern::both));
    for (const auto& [name, replacement] : std::initializer_list<std::pair<const char*, const char*>>{
        {"zero-pid", "0"}, {"negative-pid", "-1"}, {"overflow-pid", "4294967296"}, {"spaced-pid", " 42"}})
    { auto bad = valid; bad.set(2, replacement); record(name, !arguments(bad, parsed)); }
    auto extra = valid; extra.add("unexpected"); record("extra-argument", !arguments(extra, parsed));
    auto missing = valid; missing.remove(4); record("missing-stop-event", !arguments(missing, parsed));
    auto wrongEvent = valid; wrongEvent.set(4, event.replace("Stop-42-", "Stop-43-")); record("wrong-route-event", !arguments(wrongEvent, parsed));
    auto overflowTime = valid; overflowTime.set(3, "18446744073709551616"); record("overflow-route-time", !arguments(overflowTime, parsed));
    // Encode identical channels, then select one channel exactly as the native
    // mono adapter does. No alternate float/integer quantizer exists here.
    for (const auto type : {PcmCodec::Type::float32, PcmCodec::Type::signedInteger})
    {
        const uint16_t bits = type == PcmCodec::Type::float32 ? 32 : 24;
        PcmCodec codec; const PcmCodec::Format format{48000, 2, bits, bits, uint16_t(bits / 4), type, 3};
        std::vector<float> left(193), right(193);
        for (size_t n = 0; n < left.size(); ++n) left[n] = right[n] = signalSample(n + 49000, 48000);
        std::vector<std::byte> bytes(left.size() * format.blockAlign);
        bool same = codec.prepare(format, PcmCodec::Dither::off, 1, left.size()) && codec.encode(left, right, bytes);
        for (size_t n = 0; same && n < left.size(); ++n)
            same = std::memcmp(bytes.data() + n * format.blockAlign, bytes.data() + n * format.blockAlign + bits / 8, bits / 8) == 0;
        record(type == PcmCodec::Type::float32 ? "mono-adapter-float" : "mono-adapter-pcm24", same);
    }
    result->setProperty("count", passed + failed);
    result->setProperty("passed", passed); result->setProperty("failed", failed);
    result->setProperty("checks", juce::var(checks));
    return juce::var(result);
}
}
