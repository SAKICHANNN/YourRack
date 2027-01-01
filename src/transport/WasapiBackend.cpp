#include "CaptureTimingJson.h"
#include "CaptureServiceHistory.h"
#include "WasapiBackend.h"
#include "AsioOutput.h"
#include "AsioInputBlocks.h"
#include "WasapiFormat.h"
#include "SharedSilenceFeeder.h"
#include "SharedStreamEffects.h"
#include "CaptureServiceWait.h"
#include "RenderQuantum.h"
#include "AudioThreadPriority.h"
#include "WasapiStartup.h"
#include "WasapiRaw.h"
#include "WasapiSessionDisconnect.h"
#include "WasapiRenderBuffer.h"
#include "OutputStartupFade.h"
#include "OutputStopFade.h"
#include "OutputLineage.h"
#include "CaptureContinuity.h"
#include "CaptureGapConcealment.h"
#include "CaptureRetention.h"
#include "CaptureRecoveryPcm.h"
#include "InputTestTone.h"
#include "audio/TruePeakMeter.h"
#include <audioclient.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <new>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

namespace aura
{
using Microsoft::WRL::ComPtr;
namespace
{
bool validOutputBackend(WasapiBackend::OutputBackend value) noexcept
{ return value == WasapiBackend::OutputBackend::wasapi || value == WasapiBackend::OutputBackend::asio; }
bool validAsioDriverId(std::wstring_view value) noexcept
{
    if (value.size() != 38 || value.front() != L'{' || value.back() != L'}') return false;
    for (size_t n = 1; n < 37; ++n)
    {
        if (n == 9 || n == 14 || n == 19 || n == 24) { if (value[n] != L'-') return false; }
        else if (!((value[n] >= L'0' && value[n] <= L'9') || (value[n] >= L'A' && value[n] <= L'F')
            || (value[n] >= L'a' && value[n] <= L'f'))) return false;
    }
    return true;
}
bool validAsioConfig(const WasapiBackend::Config& config) noexcept
{
    if (config.asioCaptureInput && (!config.captureId.empty() || config.loopback || config.exclusiveInput
        || config.stereoDownmix || config.inputPcm24In32 || config.inputSampleRate || config.inputPeriodFrames
        || config.asioRecoveryGuard.enabled || config.asioInputLeftChannel==config.asioInputRightChannel
        || config.asioInputLeftChannel>INT32_MAX || config.asioInputRightChannel>INT32_MAX
        || !transport::supportedSampleRate(config.outputRate) || !config.outputPeriodFrames || config.outputPeriodFrames>8192
        || config.workerQuanta>transport::maximumReservedQuanta
        || (config.outputPeriodFrames+transport::frames-1)/transport::frames>config.workerQuanta)) return false;
    const bool systemEntry = !config.systemTargetRenderId.empty() && !config.systemFallbackRenderId.empty();
    if (config.systemTargetRenderId.empty() != config.systemFallbackRenderId.empty()
        || (systemEntry && (_wcsicmp(config.systemTargetRenderId.c_str(), config.systemFallbackRenderId.c_str()) == 0
            || (config.loopback ? _wcsicmp(config.captureId.c_str(), config.systemTargetRenderId.c_str()) != 0
                : _wcsicmp(config.captureId.c_str(), config.systemTargetRenderId.c_str()) == 0)
            || _wcsicmp(config.captureId.c_str(), config.systemFallbackRenderId.c_str()) == 0))) return false;
    return validAsioDriverId(config.asioDriverId) && config.asioLeftChannel != config.asioRightChannel
        && config.asioLeftChannel <= INT32_MAX && config.asioRightChannel <= INT32_MAX
        && (!config.entryGate || systemEntry) && (!systemEntry || !config.loopback || config.loopbackKeepAlive)
        && (!config.asioRecoveryGuard.enabled || (!systemEntry && !config.entryGate && config.asioRecoveryGuard.valid()))
        && !config.rawOutput && !config.exclusiveOutput
        && config.outputFormat == OutputSampleFormat::automatic
        // These experiments do not qualify a new output backend. The native
        // ASIO branch retains publication/FIFO tracking without fabricated QPC.
        && !config.highQualitySrc && !config.experimentalClockRate && !config.retainStartupReserve
        // AURATIM1's stream-position records describe the WASAPI queue. Do not
        // relabel ASIO double-buffer chronology as that existing trace format.
        && config.timingTraceSeconds == 0;
}
struct Apartment
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
struct Event
{
    explicit Event(bool manual = false) : handle(CreateEventW(nullptr, manual, FALSE, nullptr)) {}
    HANDLE handle;
    ~Event() { if (handle) CloseHandle(handle); }
};
struct StopOnExit
{
    IAudioClient* client;
    bool started = false;
    ~StopOnExit() { if (started) client->Stop(); }
};
struct WasapiRenderStream
{
    Event event;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    ComPtr<IAudioClock> clock;
    std::optional<transport::WasapiSessionDisconnect> disconnect;
    std::shared_ptr<const SharedStreamEffects> effects;
    OutputDuckingResult ducking;
    UINT32 capacity = 0;
    WasapiRenderBuffer buffer;
    UINT64 frequency = 0;
    REFERENCE_TIME streamLatency100ns = -1;
    bool raw = false, started = false;

    ~WasapiRenderStream() { if (started) client->Stop(); }
    HRESULT stop() noexcept
    {
        const auto hr = client->Stop();
        if (SUCCEEDED(hr)) started = false;
        return hr;
    }
    void retire() noexcept
    {
        if (started) (void)stop();
        started = false;
        disconnect.reset();
        clock.Reset();
        render.Reset();
        client.Reset();
    }
    HRESULT sessionError() const noexcept { return disconnect ? disconnect->error() : S_OK; }
    HRESULT submitSilence(UINT32 count) noexcept
    {
        BYTE* bytes = nullptr;
        const auto hr = render->GetBuffer(count, &bytes);
        return FAILED(hr) ? hr : render->ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    HRESULT acquireServices(bool exclusive, HRESULT* frequencyResult = nullptr)
    {
        HRESULT hr = client->GetService(IID_PPV_ARGS(&render));
        if (FAILED(hr)) return hr;
        if (FAILED(hr = client->GetService(IID_PPV_ARGS(&clock)))) return hr;
        if (!exclusive)
        {
            (void)disconnect.emplace().attachClient(*client.Get(), event.handle);
            try { effects = std::make_shared<SharedStreamEffects>(readSharedStreamEffects(*client.Get())); }
            catch (const std::bad_alloc&) {}
        }
        ducking = configureOutputDucking(*client.Get(), exclusive);
        REFERENCE_TIME latency = 0;
        if (client->GetStreamLatency(&latency) == S_OK && latency >= 0) streamLatency100ns = latency;
        hr = clock->GetFrequency(&frequency);
        if (frequencyResult) *frequencyResult = hr;
        return FAILED(hr) || frequency ? hr : E_FAIL;
    }
};
HRESULT initializeSharedRender(IAudioClient& client, WAVEFORMATEX& format, uint32_t requested)
{
    ComPtr<IAudioClient3> lowLatency;
    auto hr = client.QueryInterface(IID_PPV_ARGS(&lowLatency));
    if (FAILED(hr)) return hr;
    UINT32 defaultPeriod = 0, fundamental = 0, minimum = 0, maximum = 0;
    hr = lowLatency->GetSharedModeEnginePeriod(&format, &defaultPeriod, &fundamental, &minimum, &maximum);
    if (FAILED(hr)) return hr;
    if (!fundamental || requested % fundamental || requested < minimum || requested > maximum)
        return AUDCLNT_E_INVALID_DEVICE_PERIOD;
    return lowLatency->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, requested, &format, nullptr);
}
WAVEFORMATEXTENSIBLE floatStereo(uint32_t rate)
{
    WAVEFORMATEXTENSIBLE f{};
    f.Format = { WAVE_FORMAT_EXTENSIBLE, 2, rate, rate * 8, 8, 32, 22 };
    f.Samples.wValidBitsPerSample = 32;
    f.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    f.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return f;
}
bool stereoFloat(const WAVEFORMATEX* f)
{
    if (!f || f->nChannels != 2 || f->wBitsPerSample != 32 || f->nBlockAlign != 8
        || f->nAvgBytesPerSec != f->nSamplesPerSec * 8) return false;
    if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (f->wFormatTag != WAVE_FORMAT_EXTENSIBLE || f->cbSize < 22) return false;
    const auto& x = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
    return IsEqualGUID(x.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
        && x.Samples.wValidBitsPerSample == 32
        && x.dwChannelMask == (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
}
HRESULT selectExclusiveCaptureFormat(IAudioClient& client, const WAVEFORMATEX* mix,
    uint32_t requestedRate, bool pcm24In32, WAVEFORMATEXTENSIBLE& wave, PcmCodec::Format& pcm) noexcept
{
    return selectExclusiveCaptureWaveFormat(requestedRate, mix, pcm24In32, wave, pcm,
        [&](const WAVEFORMATEX* format)
        { return client.IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, format, nullptr); });
}
HRESULT exclusiveCapturePeriod(IAudioClient& client, uint32_t rate, uint32_t requestedFrames,
    REFERENCE_TIME& period) noexcept
{
    if (!rate || requestedFrames > 8192) return E_INVALIDARG;
    if (requestedFrames) period = static_cast<REFERENCE_TIME>(std::llround(1e7 * requestedFrames / rate));
    else
    {
        const auto hr = client.GetDevicePeriod(&period, nullptr);
        if (FAILED(hr)) return hr;
    }
    // Event-driven exclusive capture exposes one entire endpoint buffer per
    // pass. Both the requested/default period and later aligned size must fit
    // the existing fixed packet storage.
    if (period <= 0) return AUDCLNT_E_INVALID_DEVICE_PERIOD;
    const auto frames = std::llround(static_cast<double>(period) * rate / 1e7);
    return frames > 0 && frames <= 8192 ? S_OK : E_BOUNDS;
}
HRESULT activate(const std::wstring& id, EDataFlow expected, ComPtr<IAudioClient>& client)
{
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) return hr;
    ComPtr<IMMDevice> device;
    if (FAILED(hr = enumerator->GetDevice(id.c_str(), &device))) return hr;
    ComPtr<IMMEndpoint> endpoint;
    if (FAILED(hr = device.As(&endpoint))) return hr;
    EDataFlow flow;
    if (FAILED(hr = endpoint->GetDataFlow(&flow))) return hr;
    if (flow != expected) return E_INVALIDARG;
    return device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
}
std::string utf8(const wchar_t* s)
{
    if (!s) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(bytes), '\0');
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, s, -1, result.data(), bytes, nullptr, nullptr);
    if (!result.empty()) result.pop_back();
    return result;
}
std::string quoted(const std::string& s)
{
    std::ostringstream out; out << '"';
    for (unsigned char c : s)
    {
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(c) << std::dec;
        else out << c;
    }
    return out.str() + '"';
}
struct TimingTrace
{
    struct Capture { uint64_t pcmOffset, deviceFrame, qpc; uint32_t frames, flags; };
    struct Render { uint64_t pcmOffset, streamFrame; uint32_t frames, submitted, flags, reserved; };
    struct Clock { uint64_t position, qpc, released; uint32_t kind; int32_t result; };
    static_assert(sizeof(Capture) == 32 && sizeof(Render) == 32 && sizeof(Clock) == 32);
    // The raw format deliberately has no native-size/pointer fields. Windows
    // targets are LE and IEEE float32; record sizes are explicitly checked.
    static_assert(std::endian::native == std::endian::little && sizeof(float) == 4
        && std::numeric_limits<float>::is_iec559);
    std::vector<float> input, output;
    std::vector<Capture> captures;
    std::vector<Render> renders;
    std::vector<Clock> clocks;
    uint64_t inputFrames = 0, outputFrames = 0, accepted = 0, released = 0, initialSilent = 0;
    size_t captureCount = 0, renderCount = 0, clockCount = 0;
    uint64_t inputLimit = 0, outputLimit = 0, frequency = 0;
    uint32_t inputFlags = 0, outputFlags = 0, clockFlags = 0;
    HRESULT preparationError = S_OK, frequencyResult = E_PENDING;
    bool active = false, clockFinished = false;
    void prepare(uint32_t seconds, uint32_t outputRate) noexcept
    {
        if (!seconds) return;
        try
        {
            input.resize(size_t(audioSampleRates.back()) * seconds * 2);
            outputLimit = uint64_t(outputRate) * seconds;
            output.resize(size_t(outputLimit) * 2);
            // The record limit is independent of callback size. Unusually tiny
            // packets stop diagnostics at this cap, never the audio stream.
            const size_t records = size_t(seconds) * 2000 + 256;
            captures.resize(records); renders.resize(records); clocks.resize(records);
            active = true;
        }
        catch (...) { preparationError = E_OUTOFMEMORY; }
    }
    void capture(const float* const channels[2], uint32_t count, uint64_t position, uint64_t qpc, uint32_t flags) noexcept
    {
        if (!active) return;
        accepted += count;
        if (inputFlags) return;
        if (captureCount == captures.size()) { inputFlags |= 4; return; }
        const auto copied = static_cast<uint32_t>(std::min<uint64_t>(count, inputLimit - inputFrames));
        if (copied)
        {
            captures[captureCount++] = {inputFrames, position, qpc, copied, flags};
            for (uint32_t n = 0; n < copied; ++n)
            { input[size_t(inputFrames + n) * 2] = channels[0][n]; input[size_t(inputFrames + n) * 2 + 1] = channels[1][n]; }
            inputFrames += copied;
        }
        if (inputFrames == inputLimit) inputFlags |= 1;
    }
    void render(const float* const channels[2], uint32_t count, uint32_t flags) noexcept
    {
        if (!active) return;
        const auto streamFrame = released;
        released += count;
        if (flags & 2) initialSilent += count;
        if (outputFlags) return;
        if (renderCount == renders.size()) { outputFlags |= 8; return; }
        const auto copied = static_cast<uint32_t>(std::min<uint64_t>(count, outputLimit - outputFrames));
        if (copied)
        {
            renders[renderCount++] = {outputFrames, streamFrame, copied, count, flags, 0};
            for (uint32_t n = 0; n < copied; ++n)
            {
                output[size_t(outputFrames + n) * 2] = flags ? 0.0f : channels[0][n];
                output[size_t(outputFrames + n) * 2 + 1] = flags ? 0.0f : channels[1][n];
            }
            outputFrames += copied;
        }
        if (outputFrames == outputLimit) outputFlags |= 2;
    }
    void observe(IAudioClock& clock, uint32_t kind, uint32_t outputRate) noexcept
    {
        if (!active || clockFinished) return;
        if (clockCount == clocks.size()) { clockFlags |= 16; clockFinished = true; return; }
        UINT64 position = 0, qpc = 0;
        const auto result = clock.GetPosition(&position, &qpc);
        clocks[clockCount++] = {position, qpc, released, kind, result};
        // Keep observations until the last retained output frame has actually
        // been presented, allowing interpolation between real readings.
        if (outputFlags && result == S_OK && frequency
            && static_cast<long double>(position) * outputRate >= static_cast<long double>(outputFrames) * frequency)
            clockFinished = true;
    }
    // Record an already obtained real hardware observation, never query twice.
    void observation(uint64_t position, uint64_t qpc, HRESULT result, uint32_t kind, uint32_t outputRate) noexcept
    {
        if (!active || clockFinished) return;
        if (clockCount == clocks.size()) { clockFlags |= 16; clockFinished = true; return; }
        clocks[clockCount++] = {position, qpc, released, kind, result};
        if (outputFlags && result == S_OK && frequency
            && static_cast<long double>(position) * outputRate >= static_cast<long double>(outputFrames) * frequency)
            clockFinished = true;
    }
    void drainObservation(uint64_t position, uint64_t qpc, HRESULT result) noexcept
    {
        if (!active || clockFinished) return;
        if (clockCount == clocks.size()) { clockFlags |= 16; clockFinished = true; return; }
        clocks[clockCount++] = {position, qpc, released, 3, result};
    }
};
// Optional startup evidence, not a control input. Single writer per array;
// inspect only after both threads join. The close marker does not synchronize
// capture publication with consumption or order overlapping QPC brackets.
struct StartupOccupancy
{
    static constexpr uint32_t captureCapacity = 256, renderCapacity = 512;
    struct Capture
    {
        int64_t getBeginQpc = 0, getEndQpc = 0, pushBeginQpc = 0, pushEndQpc = 0;
        // Device positions/counts are raw capture units. Publication totals use
        // the facade's clockInputRate (normalized units only in fixed mode).
        uint64_t deviceFrame = 0, deviceQpc100ns = 0, publishedBefore = 0, publishedAfter = 0;
        uint32_t frames = 0, flags = 0, gapFrames = 0;
        HRESULT getResult = E_PENDING, releaseResult = E_PENDING, pushResult = E_PENDING;
        bool bufferValid = false, pushAttempted = false, pushAccepted = false;
    };
    struct Render
    {
        // Source cursor/head/fill use clockInputRate, not the raw trace rate.
        ClockBridge::SourceObservation source;
        TimingTrace::Clock outputClock{};
        // Endpoint position at SRC quantum initiation, not that SRC output's
        // playback position: the downstream pipeline can delay or silence it.
        uint64_t streamFrame = 0, sourceFramesBefore = 0, outputClockIndex = 0;
        bool streamFrameValid = false, outputClockPresent = false;
    };
    std::array<Capture, captureCapacity> captures{};
    std::array<Render, renderCapacity> renders{};
    std::atomic<bool> closed{false}; // Render closes; capture reads before GetBuffer.
    bool enabled = false, repairsObserved = false, sourceShortageObserved = false;
    // repairsObserved means a detected gap, including a rejected/unpublished gap.
    int64_t qpcFrequency = 0, sourceWindowEndQpc = 0, markerCloseQpc = 0;
    // Source-backed OUTPUT frames, clipped to the first half-second window.
    uint64_t sourceFrameLimit = 0, sourceFramesObserved = 0, captureTotal = 0, renderTotal = 0;
    void prepare(bool requested, uint32_t outputRate) noexcept // Both threads stopped.
    {
        enabled = requested; closed.store(false, std::memory_order_relaxed);
        repairsObserved = sourceShortageObserved = false;
        sourceWindowEndQpc = markerCloseQpc = qpcFrequency = 0;
        sourceFrameLimit = (uint64_t(outputRate) + 1) / 2;
        sourceFramesObserved = captureTotal = renderTotal = 0;
        if (enabled)
        {
            LARGE_INTEGER frequency{};
            if (QueryPerformanceFrequency(&frequency)) qpcFrequency = frequency.QuadPart;
        }
    }
    static int64_t tick() noexcept
    { LARGE_INTEGER value{}; return QueryPerformanceCounter(&value) ? value.QuadPart : 0; }
    bool open() const noexcept { return enabled && !closed.load(std::memory_order_acquire); }
    struct CaptureScope
    {
        StartupOccupancy& owner;
        Capture record;
        bool recording;
        explicit CaptureScope(StartupOccupancy& o) noexcept : owner(o), recording(o.open()) {}
        ~CaptureScope()
        {
            if (!recording) return;
            owner.repairsObserved |= record.gapFrames != 0;
            if (owner.captureTotal < captureCapacity) owner.captures[size_t(owner.captureTotal)] = record;
            ++owner.captureTotal;
        }
        void beginGet() noexcept { if (recording) record.getBeginQpc = tick(); }
        void endGet(HRESULT result, uint64_t position, uint64_t qpc, uint32_t count, uint32_t flags) noexcept
        {
            if (!recording) return;
            record.getEndQpc = tick(); record.getResult = result;
            record.bufferValid = SUCCEEDED(result) && count != 0;
            if (record.bufferValid)
            { record.deviceFrame = position; record.deviceQpc100ns = qpc; record.frames = count; record.flags = flags; }
        }
        void beginPush(const CaptureClockBridge& clock, uint32_t gap) noexcept
        {
            if (!recording) return;
            record.gapFrames = gap; record.pushAttempted = true;
            record.publishedBefore = clock.publishedInputFrames();
            record.pushBeginQpc = tick();
        }
        void endPush(const CaptureClockBridge& clock, bool accepted, HRESULT result) noexcept
        {
            if (!recording) return;
            record.pushEndQpc = tick();
            record.publishedAfter = clock.publishedInputFrames();
            record.pushAccepted = accepted; record.pushResult = result;
        }
    };
    void append(Render record) noexcept // Render thread only; called while open.
    {
        record.sourceFramesBefore = sourceFramesObserved;
        if (renderTotal < renderCapacity) renders[size_t(renderTotal)] = record;
        ++renderTotal;
        sourceShortageObserved |= record.source.syntheticRecovery
            || record.source.statusAfter == ClockBridge::Status::underrun;
        if (record.source.sourceBacked)
            sourceFramesObserved += std::min<uint64_t>(record.source.requestedFrames, sourceFrameLimit - sourceFramesObserved);
        if (sourceFramesObserved == sourceFrameLimit)
        {
            sourceWindowEndQpc = record.source.sourceCallEndQpc;
            markerCloseQpc = tick();
            closed.store(true, std::memory_order_release);
        }
    }
    // Independent optional export: its failure must not change the existing
    // AURATIM1 report/stream behavior. Missing/partial JSON is incomplete evidence.
    void save(const std::wstring& directory, uint32_t inputRate, uint32_t outputRate,
        const CaptureClockBridge::Metadata& source,
        const ClockBridge::Diagnostics& diagnostic, const TimingTrace& trace,
        int32_t captureError, int32_t renderError) const noexcept
    {
        if (!enabled) return;
        try
        {
            std::ostringstream json;
            json << std::boolalpha << std::setprecision(17);
            auto number = [&](auto value) { json << '"' << value << '"'; };
            json << "{\"schemaVersion\":" << (source.fixedSrcActive ? 2 : 1) << ",\"ownerPid\":" << GetCurrentProcessId()
                << ",\"inputRate\":" << inputRate << ",\"outputRate\":" << outputRate;
            if (source.fixedSrcActive)
                json << ",\"fixedSrcActive\":true,\"rawInputRate\":" << source.rawInputRate
                    << ",\"clockInputRate\":" << source.clockInputRate
                    << ",\"publicationFrameRate\":" << source.clockInputRate
                    << ",\"fixedFirstRaw\":" << source.firstOutputRequiredRawFrames
                    << ",\"fixedReadyRawPrefix\":" << source.readyPrefixRawFrames
                    << ",\"requiredRawTargetFrames\":" << source.requiredRawTargetFrames
                    << ",\"rawPacketReserveFrames\":" << source.rawPacketReserveFrames
                    << ",\"normalizedTargetFrames\":" << source.normalizedTargetFrames
                    << ",\"captureFrameUnits\":\"raw-input\",\"sourceObservationFrameUnits\":\"clock-input\""
                    << ",\"publicationFrameUnits\":\"clock-input\"";
            json
                << ",\"targetInputFrames\":" << diagnostic.targetFrames
                << ",\"filterLookaheadInputFrames\":" << diagnostic.filterLookaheadInputFrames
                << ",\"sourceHeadOrigin\":" << std::max(0, diagnostic.filterLookaheadInputFrames - 1)
                << ",\"qpcFrequency\":"; number(qpcFrequency);
            json << ",\"sourceFrameLimit\":"; number(sourceFrameLimit);
            json << ",\"sourceFramesObserved\":"; number(sourceFramesObserved);
            json << ",\"startupInitialInputFrames\":" << diagnostic.startupInitialInputFrames
                << ",\"startupMeanErrorInputFrames\":" << diagnostic.startupMeanErrorInputFrames
                << ",\"startupObservedOutputFrames\":"; number(diagnostic.startupObservedOutputFrames);
            json << ",\"startupReferenceState\":" << diagnostic.startupReferenceState
                << ",\"startupReferenceMode\":" << diagnostic.startupReferenceMode
                << ",\"startupReferenceInputFrames\":" << diagnostic.startupReferenceInputFrames;
            json << ",\"windowComplete\":" << (sourceFramesObserved == sourceFrameLimit)
                << ",\"sourceWindowEndQpc\":"; number(sourceWindowEndQpc);
            json << ",\"markerCloseQpc\":"; number(markerCloseQpc);
            json << ",\"captureCapacity\":" << captureCapacity << ",\"renderCapacity\":" << renderCapacity
                << ",\"captureTotal\":"; number(captureTotal);
            json << ",\"renderTotal\":"; number(renderTotal);
            json << ",\"captureTruncated\":" << (captureTotal > captureCapacity)
                << ",\"renderTruncated\":" << (renderTotal > renderCapacity)
                << ",\"repairsObserved\":" << repairsObserved << ",\"sourceShortageObserved\":" << sourceShortageObserved
                << ",\"captureError\":" << captureError << ",\"renderError\":" << renderError
                << ",\"outputClockFrequency\":"; number(trace.frequency);
            json << ",\"outputClockFrequencyResult\":" << trace.frequencyResult
                << ",\"claimLimit\":\"Separate single-writer records, not concurrent snapshots. Cross-thread overlapping brackets cannot establish order. Device QPC is 100ns; software QPC is raw ticks. Source-backed is SRC success, not hardware submission or playback. sourceFramesObserved/sourceFrameLimit count source-backed OUTPUT frames. streamFrame is the endpoint position at SRC quantum initiation, not that SRC output's playback position. repairsObserved includes detected gaps rejected without publication. statusAfter is a second atomic status snapshot, not the decision read.\",\"capture\":[";
            for (size_t i = 0; i < std::min<uint64_t>(captureTotal, captureCapacity); ++i)
            {
                const auto& r = captures[i]; json << (i ? "," : "") << "{\"getBeginQpc\":"; number(r.getBeginQpc);
                json << ",\"getEndQpc\":"; number(r.getEndQpc);
                json << ",\"getResult\":" << r.getResult << ",\"bufferValid\":" << r.bufferValid << ",\"deviceFrame\":"; number(r.deviceFrame);
                json << ",\"deviceQpc100ns\":"; number(r.deviceQpc100ns);
                json << ",\"frames\":" << r.frames << ",\"flags\":" << r.flags << ",\"gapFrames\":" << r.gapFrames
                    << ",\"releaseResult\":" << r.releaseResult << ",\"pushAttempted\":" << r.pushAttempted
                    << ",\"pushAccepted\":" << r.pushAccepted << ",\"pushBeginQpc\":"; number(r.pushBeginQpc);
                json << ",\"pushEndQpc\":"; number(r.pushEndQpc);
                json << ",\"pushResult\":" << r.pushResult << ",\"publishedBefore\":"; number(r.publishedBefore);
                json << ",\"publishedAfter\":"; number(r.publishedAfter); json << '}';
            }
            json << "],\"render\":[";
            for (size_t i = 0; i < std::min<uint64_t>(renderTotal, renderCapacity); ++i)
            {
                const auto& r = renders[i]; const auto& o = r.source;
                json << (i ? "," : "") << "{\"streamFrame\":"; number(r.streamFrame);
                json << ",\"streamFrameValid\":" << r.streamFrameValid << ",\"sourceFramesBefore\":"; number(r.sourceFramesBefore);
                json << ",\"sourceCallBeginQpc\":"; number(o.sourceCallBeginQpc);
                json << ",\"sourceCallEndQpc\":"; number(o.sourceCallEndQpc);
                json << ",\"requestedFrames\":" << o.requestedFrames << ",\"called\":" << o.called
                    << ",\"headAcquired\":" << o.headAcquired << ",\"callSucceeded\":" << o.callSucceeded
                    << ",\"sourceBacked\":" << o.sourceBacked << ",\"syntheticRecovery\":" << o.syntheticRecovery
                    << ",\"acquiredHead\":"; number(o.acquiredHead);
                json << ",\"cursorBefore\":"; number(o.cursorBefore);
                json << ",\"cursorAfter\":"; number(o.cursorAfter);
                json << ",\"fractionBefore\":" << o.fractionBefore << ",\"fractionAfter\":" << o.fractionAfter
                    << ",\"correctionPpmBefore\":" << o.correctionPpmBefore << ",\"correctionPpmAfter\":" << o.correctionPpmAfter
                    << ",\"nominalRatio\":" << o.nominalRatio << ",\"statusBefore\":" << unsigned(o.statusBefore)
                    << ",\"statusAfter\":" << unsigned(o.statusAfter) << ",\"outputClockPresent\":" << r.outputClockPresent
                    << ",\"outputClockIndex\":"; number(r.outputClockIndex);
                json << ",\"outputClock\":{\"position\":"; number(r.outputClock.position);
                json << ",\"qpc100ns\":"; number(r.outputClock.qpc);
                json << ",\"released\":"; number(r.outputClock.released);
                json << ",\"kind\":" << r.outputClock.kind << ",\"result\":" << r.outputClock.result << "}}";
            }
            json << "]}\n";
            const auto bytes = json.str();
            const auto destination = std::filesystem::path(directory) / L"startup-occupancy.json";
            const HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) return;
            struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
            DWORD written = 0;
            if (WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
                && written == bytes.size()) FlushFileBuffers(file);
        }
        catch (...) {} // Optional diagnostics cannot change audio/report behavior.
    }
};
}
struct WasapiBackend::State
{
    static_assert(std::atomic<double>::is_always_lock_free);
    static_assert(std::atomic<CaptureFaultStage>::is_always_lock_free
        && std::atomic<transport::CaptureContinuity::RejectReason>::is_always_lock_free
        && std::atomic<ClockBridge::Status>::is_always_lock_free
        && std::atomic<uint64_t>::is_always_lock_free && std::atomic<int64_t>::is_always_lock_free
        && std::atomic<uint32_t>::is_always_lock_free
        && std::atomic<bool>::is_always_lock_free);
    Config config;
    // One output consumer owns this cursor across native callback sizes. The
    // fixed DSP quantum and worker/deadline ownership do not depend on a device API.
    struct RenderCursor
    {
        std::array<std::array<float, transport::frames>, 2> input{}, output{};
        uint32_t offset = transport::frames;
        bool quantumDsp = false;
        uint64_t quantumGeneration = 0;
        uint64_t lineageQuantum = 0; // Optional trace identity; survives callback splits.
        TruePeakMeter submittedPeakMeter;
        double submittedSamplePeak = 0;
        bool submittedPeakContinuous = true;
    };
    struct RenderFill
    {
        bool fault = false;
        int32_t reason = S_OK;
        uint64_t dspFrames = 0, submittedRequest = 0;
    };
    CaptureClockBridge clock;
    transport::AsioInputBlocks asioInput;
    transport::GraphHandoff pipeline;
    transport::OutputStartupFade startupFade;
    transport::OutputStopFade stopFade;
    transport::RenderTimingTail deadlineTiming; // Render writer; read only after join.
    int64_t previousSubmissionTick = 0, longestSubmissionGap = 0;
    uint64_t submissionIntervals = 0, totalSubmissionTicks = 0;
    uint64_t inputQueueObservations = 0;
    double inputQueueTotalFrames = 0, inputQueueMaxFrames = 0;
    transport::CaptureTimingTail captureTiming; // Capture writer; read only after join.
    transport::CaptureServiceHistory serviceHistory; // Two single writers; export only after both joins.
    transport::CaptureWaitCalls captureWaitCalls;
    transport::SourceFeedCalls captureSourceCalls;
    transport::CaptureServiceWait::Failure captureServiceTimerFailure; // Same writer/join boundary.
    std::atomic<int64_t> sourceStarvationRequestQpc{0}; // Render publishes, capture observes once.
    std::unique_ptr<transport::CaptureRecoveryPcm> capturePcm; // Explicit opt-in, allocated before threads.
    int64_t deadlineTick() const noexcept
    {
        if (!deadlineTiming.enabled || !deadlineTiming.frequency) return 0;
        LARGE_INTEGER tick{}; return QueryPerformanceCounter(&tick) ? tick.QuadPart : 0;
    }
    void appendCaptureTiming(transport::CaptureTimingTail::Record record) noexcept
    {
        if (!captureTiming.enabled || captureTiming.frozen) return;
        if (!captureTiming.firstSourceStarvation.present)
        {
            const auto requested = sourceStarvationRequestQpc.load(std::memory_order_acquire);
            if (requested > 0) captureTiming.markSourceStarvation(requested, deadlineTick());
        }
        captureTiming.append(record);
    }
    void observeSourceStarvation(const transport::RenderQuantumTiming& quantum) noexcept
    {
        if (config.asioCaptureInput || !deadlineTiming.enabled || deadlineTiming.frequency <= 0
            || deadlineTiming.firstSourceStarvation.present || deadlineTiming.firstSourceStarvation.qpcUnavailable) return;
        const auto d = clock.diagnostics(); // Never queried by this observer when disabled.
        if (!d.underruns) return;
        transport::SourceStarvationObservation observation;
        observation.underruns = d.underruns; observation.insertedFrames = d.insertedOutputFrames;
        observation.episodes = d.recoveryEpisodes; observation.pushedFrames = d.pushedFrames;
        observation.renderedFrames = d.renderedFrames; observation.clockStatus = static_cast<uint32_t>(d.status);
        observation.targetFrames = d.targetFrames; observation.capacityFrames = d.capacityFrames;
        observation.filterLookahead = d.filterLookaheadInputFrames;
        observation.availableInputFrames = d.bufferedInputFrames; observation.committedCorrectionPpm = d.correctionPpm;
        observation.deadlineMisses = pipeline.deadlineMisses(); observation.lateDropped = pipeline.lateDropped();
        observation.quantum = quantum;
        if (deadlineTiming.markSourceStarvation(observation))
            sourceStarvationRequestQpc.store(quantum.endQpc, std::memory_order_release);
    }
    Event stopEvent{true}, setupEvent{true}, renderStartedEvent{true}, workerPreparedEvent{true};
    transport::Shared* pendingStartupWorker = nullptr; // Borrowed through backend stop.
    HANDLE pendingStartupInputReady = nullptr;
    std::atomic<bool> workerPrepared{false};
    std::thread captureThread, renderThread;
    // Timing-only identity: each audio thread writes its own ID once. Export
    // reads these after both joins, alongside the existing retained QPC tail.
    DWORD captureTimingThreadId = 0, renderTimingThreadId = 0;
    std::atomic<bool> stopping{false}, capturePrepared{false}, renderArmed{false}, stopCapture{false}, drainCompleted{false};
    std::atomic<int32_t> captureError{0}, renderError{0};
    std::atomic<OutputDuckingState> outputDuckingState{OutputDuckingState::notAttempted};
    std::atomic<int32_t> outputDuckingError{0};
    std::atomic<uint32_t> inputRate{0}, captureSize{0}, renderSize{0}, actualPeriod{0};
    std::atomic<uint32_t> inputBits{0}, inputValid{0}, inputPeriod{0};
    std::atomic<uint32_t> inputChannels{0}, inputChannelMask{0};
    std::atomic<bool> inputFloat{false}, inputExclusive{false};
    std::atomic<uint32_t> outputClientRate{0};
    std::atomic<uint32_t> asioOutputLatency{0};
    std::atomic<bool> asioOutputLatencyKnown{false};
    std::atomic<uint32_t> asioInputLatency{0}, asioInputPadding{0};
    std::atomic<bool> asioInputLatencyKnown{false};
    std::atomic<uint64_t> asioAcceptedInput{0};
    std::atomic<uint32_t> asioMinFrames{0}, asioMaxFrames{0}, asioPreferredFrames{0};
    std::atomic<int32_t> asioGranularity{0}, asioNativeType{-1};
    std::atomic<uint64_t> discontinuitiesAfterRenderStart{0}, timestampErrors{0}, misses{0}, dropped{0}, clipped{0}, conversionFailures{0};
    std::atomic<uint64_t> candidateMisses{0}, candidateDropped{0};
    std::atomic<bool> stoppedOnActiveDeadline{false};
    std::atomic<uint64_t> sharedWriteDeferrals{0};
    std::atomic<uint64_t> discontinuitiesBeforeRenderStart{0};
    std::atomic<int> firstCapturePacketDiscontinuity{-1};
    std::atomic<uint32_t> outputBits{0}, outputValid{0};
    std::atomic<bool> outputFloat{false}, outputDither{false};
    std::atomic<std::shared_ptr<const SharedStreamEffects>> startupOutputEffects;
    // Route control publishes a request, render owns admission completion and
    // both clients. A closing render owner can revoke a control-side reservation.
    enum class SharedModeSlot : uint32_t { closed, ready, publishing, pending };
    std::atomic<SharedModeSlot> sharedModeSlot{SharedModeSlot::closed};
    std::atomic<uint64_t> sharedModeRequest{0}, sharedModeCompleted{0};
    std::atomic<int32_t> sharedModeResult{S_OK};
    std::atomic<uint32_t> sharedModeBufferFrames{0};
    std::atomic<bool> activeRawOutput{false};
    std::atomic<bool> silentPrefillEnabled{false};
    std::atomic<int64_t> wasapiOutputStreamLatency100ns{-1};
    bool acceptsSharedModeRequest() const noexcept
    {
        return !stopping.load() && !stopCapture.load() && !drainRequested.load()
            && SUCCEEDED(externalFault.load()) && SUCCEEDED(captureError.load())
            && capturePhase.load() == Phase::active && renderPhase.load() == Phase::active
            && pipeline.snapshot().phase == transport::GraphHandoff::Phase::idle;
    }
    void finishSharedMode(HRESULT result, uint32_t standbyFrames) noexcept
    {
        sharedModeResult.store(result, std::memory_order_relaxed);
        sharedModeCompleted.store(sharedModeRequest.load(std::memory_order_relaxed), std::memory_order_release);
        sharedModeBufferFrames.store(standbyFrames, std::memory_order_relaxed);
        sharedModeSlot.store(standbyFrames ? SharedModeSlot::ready : SharedModeSlot::closed, std::memory_order_release);
    }
    std::atomic<int32_t> keepAliveError{0};
    std::atomic<uint32_t> keepAliveSize{0};
    std::atomic<uint64_t> keepAliveSubmitted{0}, emptyCapturePolls{0}, captureProgressTimeouts{0};
    std::atomic<uint64_t> sharedCaptureTimedPolls{0}, sharedCaptureTimedFrames{0}, sharedCaptureEmptyTimedPolls{0};
    std::atomic<bool> keepAliveRunning{false};
    std::atomic<Phase> capturePhase{Phase::idle}, renderPhase{Phase::idle};
    std::atomic<bool> captureStarted{false}, renderStarted{false}, keepAliveStarted{false};
    std::atomic<uint64_t> submittedDsp{0};
    std::atomic<int32_t> externalFault{0};
    std::atomic<bool> drainRequested{false};
    std::atomic<uint64_t> graphSubmitted{0};
    std::atomic<double> captureSignalEnergy{0}, renderSignalEnergy{0};
    std::atomic<double> renderSamplePeak{0}, renderEstimatedPeak{0};
    std::atomic<double> renderLatestOverloadPeak{0};
    std::atomic<bool> renderPeakObserved{false}, renderPeakValid{false};
    std::atomic<uint64_t> lastClippingTick{0}, lastEstimatedOverloadTick{0};
    std::atomic<uint64_t> captureSignalFrames{0}, renderSignalFrames{0};
    std::atomic<uint64_t> renderEncodedSignalFrames{0};
    transport::InputTestToneDetector captureTestTone; // Owned by the active capture callback/thread.
    std::atomic<uint64_t> captureTestToneFrames{0};
    std::atomic<uint64_t> renderTestToneFrames{0};
    std::array<std::atomic<uint64_t>, 2> renderTestIsolatedEnd{};
    std::atomic<uint64_t> captureTestObservedFrames{0}, captureTestPeakFrames{0};
    std::array<std::atomic<uint64_t>, 2> captureTestIsolatedEnd{};
    void observeTestInput(const float* const pcm[2], uint32_t count, double energy, bool hasSignal, uint64_t peakFrames) noexcept
    {
        const auto match = captureTestTone.measure(pcm, count, energy, hasSignal);
        if (match.frames) captureTestToneFrames.fetch_add(match.frames, std::memory_order_relaxed);
        if (peakFrames) captureTestPeakFrames.fetch_add(peakFrames, std::memory_order_relaxed);
        for (size_t channel = 0; channel < match.isolatedEnd.size(); ++channel)
            if (match.isolatedEnd[channel]) captureTestIsolatedEnd[channel].store(match.isolatedEnd[channel], std::memory_order_relaxed);
        captureTestObservedFrames.store(captureTestTone.observedFrames(), std::memory_order_release);
    }
    std::atomic<uint64_t> captureRecoveries{0}, captureConcealedFrames{0}, captureWaveformConcealedFrames{0};
    std::atomic<CaptureFaultStage> captureFaultStage{CaptureFaultStage::none};
    std::atomic<int32_t> captureFaultError{0};
    std::atomic<transport::CaptureContinuity::RejectReason> captureFaultReject{transport::CaptureContinuity::RejectReason::none};
    std::atomic<bool> captureFaultHasPacket{false}, captureFaultAnchored{false}, captureFaultGapKnown{false};
    std::atomic<uint64_t> captureFaultPosition{0}, captureFaultExpected{0}, captureFaultGap{0};
    std::atomic<uint32_t> captureFaultFrames{0}, captureFaultFlags{0}, captureFaultRate{0};
    std::atomic<ClockBridge::Status> captureFaultClockStatus{ClockBridge::Status::unprepared};
    std::atomic<double> captureFaultFill{0};
    TimingTrace trace; // Capture/render each own their arrays until stop/join.
    transport::OutputLineage outputLineage; // Render only; export after both joins.
    StartupOccupancy startupOccupancy;
    RenderFill fillRenderPcm(RenderCursor& cursor, float* const destination[2], uint32_t count,
        bool draining, bool collectTiming, transport::NativeRenderService* service = nullptr,
        bool measureInputQueue = false) noexcept
    {
        auto& s = *this;
        RenderFill result;
        float* bridge[2]{cursor.input[0].data(), cursor.input[1].data()};
        const float* input[2]{cursor.input[0].data(), cursor.input[1].data()};
        float* output[2]{cursor.output[0].data(), cursor.output[1].data()};
        for (uint32_t n = 0; n < count;)
        {
            const bool requested = s.drainRequested.load();
            if (requested && !draining && !result.fault && !s.stopFade.begun()
                && s.startupFade.durationFrames() != 0
                && s.startupFade.progressedFrames() == s.startupFade.durationFrames()
                && s.pipeline.idle() && !s.stopCapture.load())
                s.stopFade.begin();
            const bool stoppingProgramme = s.stopFade.begun();
            if (cursor.offset == transport::frames)
            {
                cursor.offset = 0;
                cursor.quantumDsp = false;
                cursor.quantumGeneration = 0;
                cursor.lineageQuantum = 0;
                // The first abort latches the handoff. Remaining quanta in the
                // same native buffer must stay silent without a second abort.
                if (draining || result.fault)
                {
                    for (auto& channel : cursor.output) channel.fill(0);
                    if (s.outputLineage.recording())
                        cursor.lineageQuantum = s.outputLineage.quantum(n, {}, {}, false, result.fault, draining);
                }
                else
                {
                    transport::RenderQuantumTiming quantumTiming;
                    const auto priorInputSequence = collectTiming ? s.pipeline.timingInputSequence() : 0;
                    if (collectTiming)
                    {
                        quantumTiming.callback = s.deadlineTiming.callbackTotal; quantumTiming.frameOffset = n;
                        quantumTiming.beginQpc = s.deadlineTick();
                    }
                    const bool collectStartup = s.startupOccupancy.open();
                    StartupOccupancy::Render startupRender;
                    if (collectStartup)
                    {
                        startupRender.streamFrame = s.trace.released + n;
                        startupRender.streamFrameValid = s.trace.active;
                        startupRender.outputClockPresent = s.trace.clockCount != 0;
                        if (startupRender.outputClockPresent)
                        {
                            startupRender.outputClockIndex = s.trace.clockCount - 1;
                            startupRender.outputClock = s.trace.clocks[s.trace.clockCount - 1];
                        }
                    }
                    const auto renderSource = [&](auto& source) noexcept
                    { return transport::renderHandoffQuantum(source, s.pipeline,
                        s.externalFault.load(), s.captureError.load(), requested && !(stoppingProgramme && s.pipeline.idle()),
                        bridge, input, output,
                        (collectStartup || s.outputLineage.recording() || service || measureInputQueue) ? &startupRender.source : nullptr); };
                    const auto quantum = s.config.asioCaptureInput ? renderSource(s.asioInput) : renderSource(s.clock);
                    const auto& observed = startupRender.source;
                    if (measureInputQueue && !quantum.drain && observed.headAcquired && observed.sourceBacked
                        && observed.statusBefore == ClockBridge::Status::running && observed.acquiredHead >= observed.cursorBefore)
                    {
                        const double queuedFrames = double(observed.acquiredHead - observed.cursorBefore) - observed.fractionBefore;
                        ++s.inputQueueObservations;
                        s.inputQueueTotalFrames += queuedFrames;
                        s.inputQueueMaxFrames = std::max(s.inputQueueMaxFrames, queuedFrames);
                    }
                    if (service && startupRender.source.called)
                    { ++service->sourceCalls; service->lastSource = startupRender.source; }
                    if (collectStartup) s.startupOccupancy.append(startupRender);
                    if (s.outputLineage.recording())
                        cursor.lineageQuantum = s.outputLineage.quantum(n, startupRender.source,
                            s.pipeline.callIdentity(), quantum.processedOutput, quantum.drain, stoppingProgramme);
                    if (collectTiming && !s.deadlineTiming.frozen)
                    {
                        quantumTiming.endQpc = s.deadlineTick();
                        const auto sequence = s.pipeline.timingInputSequence();
                        if (sequence != priorInputSequence)
                        { quantumTiming.inputSequence = sequence; quantumTiming.inputPushQpc = s.pipeline.timingInputPushQpc(); }
                        quantumTiming.processedOutput = quantum.processedOutput; quantumTiming.drain = quantum.drain;
                        s.deadlineTiming.appendQuantum(quantumTiming);
                        s.observeSourceStarvation(quantumTiming);
                        if (quantum.drain && s.pipeline.firstDeadlineMiss().present)
                        { s.deadlineTiming.firstMiss = s.pipeline.firstDeadlineMiss(); s.deadlineTiming.frozen = true; }
                    }
                    cursor.quantumDsp = quantum.processedOutput;
                    cursor.quantumGeneration = s.pipeline.outputRequest();
                    result.fault |= quantum.drain;
                    if (FAILED(quantum.error)) result.reason = quantum.error;
                }
                if (result.fault)
                {
                    s.stoppedOnActiveDeadline.store(s.pipeline.stoppedOnActiveDeadline(), std::memory_order_relaxed);
                    s.stopCapture = true;
                }
                s.misses = s.pipeline.activeDeadlineMisses(); s.dropped = s.pipeline.activeLateDropped();
                s.candidateMisses.store(s.pipeline.candidateDeadlineMisses(), std::memory_order_relaxed);
                s.candidateDropped.store(s.pipeline.candidateLateDropped(), std::memory_order_relaxed);
            }
            const uint32_t span = std::min(count - n, transport::frames - cursor.offset);
            const uint32_t programmeSpan = stoppingProgramme ? std::min(span, s.stopFade.remainingFrames()) : span;
            const auto copy = [&](uint32_t offset, uint32_t frames) noexcept
            {
                s.startupFade.copyStereo(cursor.output[0].data() + cursor.offset + offset,
                    cursor.output[1].data() + cursor.offset + offset, destination[0] + n + offset,
                    destination[1] + n + offset, frames, cursor.quantumDsp && !result.fault && !draining);
                if (stoppingProgramme)
                    s.stopFade.applyStereo(destination[0] + n + offset, destination[1] + n + offset,
                        frames, result.fault || draining);
            };
            auto* piece = s.outputLineage.recording() ? s.outputLineage.piece(cursor.lineageQuantum, n, cursor.offset,
                span, cursor.quantumDsp, result.fault, draining || stoppingProgramme, s.startupFade.durationFrames(),
                s.startupFade.progressedFrames(), s.startupFade.gain()) : nullptr;
            if (piece)
            {
                copy(0, piece->frames);
                piece->fadeAfter = s.startupFade.progressedFrames();
                piece->gainAfter = s.startupFade.gain();
                if (piece->frames < span) copy(piece->frames, span - piece->frames);
            }
            else copy(0, span);
            if (cursor.quantumDsp && programmeSpan)
            {
                result.dspFrames += programmeSpan;
                if (cursor.quantumGeneration) result.submittedRequest = cursor.quantumGeneration;
            }
            cursor.offset += span;
            if (!draining && !result.fault && s.stopFade.complete())
            {
                // A native buffer can end mid-quantum. Discard its unplayed
                // remainder so neither this callback nor the next can replay it.
                cursor.offset = transport::frames;
                result.fault = true;
                s.stopCapture = true;
            }
            n += span;
        }
        return result;
    }
    void recordRenderSubmission(RenderCursor& cursor, const float* const pcm[2], uint32_t count,
        bool converted, const RenderFill& filled) noexcept
    {
        if (!converted)
        {
            cursor.submittedPeakContinuous = false;
            renderPeakValid.store(false, std::memory_order_relaxed);
        }
        trace.render(pcm, count, converted ? 0 : 1);
        if (!converted) return;
        double energy = 0;
        uint64_t signalFrames = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const double left = pcm[0][i], right = pcm[1][i];
            if (std::isfinite(left) && std::isfinite(right))
                cursor.submittedSamplePeak = std::max({cursor.submittedSamplePeak, std::abs(left), std::abs(right)});
            energy += left * left + right * right;
            signalFrames += std::abs(left) > 1.0e-7 || std::abs(right) > 1.0e-7;
        }
        renderSignalEnergy.store(renderSignalEnergy.load(std::memory_order_relaxed) + energy, std::memory_order_relaxed);
        renderSignalFrames.fetch_add(signalFrames, std::memory_order_relaxed);
        const auto bufferPeak = cursor.submittedPeakMeter.process(pcm[0], pcm[1], count);
        const bool peakValid = cursor.submittedPeakContinuous && cursor.submittedPeakMeter.valid();
        if (peakValid && bufferPeak > 1.0)
        {
            renderLatestOverloadPeak.store(bufferPeak, std::memory_order_relaxed);
            lastEstimatedOverloadTick.store(GetTickCount64(), std::memory_order_release);
        }
        renderSamplePeak.store(cursor.submittedSamplePeak, std::memory_order_relaxed);
        renderEstimatedPeak.store(cursor.submittedPeakMeter.maximum(), std::memory_order_relaxed);
        renderPeakValid.store(peakValid, std::memory_order_relaxed);
        renderPeakObserved.store(true, std::memory_order_release);
        submittedDsp.fetch_add(filled.dspFrames, std::memory_order_relaxed);
        if (filled.submittedRequest) graphSubmitted.store(filled.submittedRequest, std::memory_order_release);
    }
    void observeClippedSamples(uint64_t total) noexcept
    {
        const auto previous = clipped.load(std::memory_order_relaxed);
        if (total == previous) return;
        if (total > previous)
            lastClippingTick.store(GetTickCount64(), std::memory_order_relaxed);
        clipped.store(total);
    }
    void resetCaptureFault() noexcept // Only while both callbacks are stopped.
    {
        captureFaultStage = CaptureFaultStage::none; captureFaultError = 0;
        captureFaultReject = transport::CaptureContinuity::RejectReason::none;
        captureFaultHasPacket = false; captureFaultAnchored = false; captureFaultGapKnown = false;
        captureFaultPosition = 0; captureFaultExpected = 0; captureFaultGap = 0;
        captureFaultFrames = 0; captureFaultFlags = 0; captureFaultRate = 0;
        captureFaultClockStatus = ClockBridge::Status::unprepared; captureFaultFill = 0;
    }
    void recordCaptureFault(const CaptureFault& fault) noexcept // Capture thread is the sole writer.
    {
        if (captureFaultStage.load(std::memory_order_relaxed) != CaptureFaultStage::none) return;
        captureFaultError.store(fault.error, std::memory_order_relaxed);
        captureFaultReject.store(fault.rejectReason, std::memory_order_relaxed);
        captureFaultHasPacket.store(fault.hasPacket, std::memory_order_relaxed);
        captureFaultAnchored.store(fault.anchored, std::memory_order_relaxed);
        captureFaultGapKnown.store(fault.forwardGapKnown, std::memory_order_relaxed);
        captureFaultPosition.store(fault.position, std::memory_order_relaxed);
        captureFaultExpected.store(fault.expectedPosition, std::memory_order_relaxed);
        captureFaultGap.store(fault.forwardGapFrames, std::memory_order_relaxed);
        captureFaultFrames.store(fault.packetFrames, std::memory_order_relaxed);
        captureFaultFlags.store(fault.packetFlags, std::memory_order_relaxed);
        captureFaultRate.store(fault.inputRate, std::memory_order_relaxed);
        captureFaultClockStatus.store(fault.clockStatus, std::memory_order_relaxed);
        captureFaultFill.store(fault.bufferedInputFrames, std::memory_order_relaxed);
        captureFaultStage.store(fault.stage, std::memory_order_release); // Publish the one record last.
    }
    CaptureFault captureFault() const noexcept
    {
        const auto stage = captureFaultStage.load(std::memory_order_acquire);
        if (stage == CaptureFaultStage::none) return {};
        return {stage, captureFaultError.load(std::memory_order_relaxed), captureFaultReject.load(std::memory_order_relaxed),
            captureFaultHasPacket.load(std::memory_order_relaxed), captureFaultAnchored.load(std::memory_order_relaxed), captureFaultGapKnown.load(std::memory_order_relaxed),
            captureFaultPosition.load(std::memory_order_relaxed), captureFaultExpected.load(std::memory_order_relaxed), captureFaultGap.load(std::memory_order_relaxed),
            captureFaultFrames.load(std::memory_order_relaxed), captureFaultFlags.load(std::memory_order_relaxed), captureFaultRate.load(std::memory_order_relaxed),
            captureFaultClockStatus.load(std::memory_order_relaxed), captureFaultFill.load(std::memory_order_relaxed)};
    }
};
WasapiBackend::WasapiBackend() : state(std::make_unique<State>()) {}
WasapiBackend::~WasapiBackend() { stop(); }
uint32_t WasapiBackend::requiredPrefill(uint32_t maximumOutputFrames, uint32_t inputRate, uint32_t outputRate,
    bool highQualitySrc) noexcept
{
    if (highQualitySrc) return highQualityPairAvailable(inputRate, outputRate)
        ? CaptureClockBridge::requiredFixedPrefill(inputRate,outputRate,maximumOutputFrames) : 0;
    if (!maximumOutputFrames || maximumOutputFrames > 8192
        || !transport::supportedSampleRate(inputRate) || !transport::supportedSampleRate(outputRate)) return 0;
    const uint32_t wholeQuanta = (maximumOutputFrames + transport::frames - 1) / transport::frames * transport::frames;
    const auto lookahead = uint32_t(ClockBridge::filterLookaheadForRates(inputRate, outputRate));
    return std::max(ClockBridge::minimumTrackingTarget(inputRate, outputRate, transport::frames),
        static_cast<uint32_t>(std::ceil(double(wholeQuanta) * inputRate / outputRate * 1.0005)) + lookahead);
}
uint32_t WasapiBackend::faultDrainFrames(uint32_t endpointFrames) noexcept
{
    if (!endpointFrames || endpointFrames > 8192) return 0;
    // Include an endpoint's queued frames and the entire 64-sample ramp, even
    // when the endpoint's callback is shorter than that ramp.
    return std::max(2 * endpointFrames, endpointFrames + 64);
}
bool WasapiBackend::canPrepareBeforeWorker(const Config& config) noexcept
{
    return config.outputBackend == OutputBackend::wasapi && !config.exclusiveInput
        && !(config.rawOutput && config.exclusiveOutput) && !config.entryGate
        && _wcsicmp(config.captureId.c_str(), config.renderId.c_str()) != 0;
}
bool WasapiBackend::start(const Config& config, transport::Shared& channel, HANDLE inputReady, WorkerStartup startup)
{
    const bool asio = config.outputBackend == OutputBackend::asio;
    const bool preparing = startup == WorkerStartup::preparing;
    if (state->captureThread.joinable() || state->renderThread.joinable()
        || !validOutputBackend(config.outputBackend) || (asio && !validAsioConfig(config))
        || (!asio && (config.asioRecoveryGuard.enabled || config.asioCaptureInput))
        || (config.rawOutput && config.exclusiveOutput)
        || (config.exclusiveInput && (config.loopback || config.stereoDownmix)) || config.inputPeriodFrames > 8192
        || (config.inputPcm24In32 && (!config.exclusiveInput || config.loopback))
        || (config.inputSampleRate && (!config.exclusiveInput || config.loopback || !transport::supportedSampleRate(config.inputSampleRate)))
        || (!config.exclusiveInput && config.inputPeriodFrames != 0)
        || (config.entryGate && ((!asio && !config.exclusiveOutput) || config.rawOutput))
        || (asio && !config.systemTargetRenderId.empty() && !config.entryGate)
        || !validOutputSampleFormat(config.outputFormat)
        || (config.highQualitySrc && (config.retainStartupReserve || config.experimentalClockRate))
        || (config.highQualitySrc && !highQualityOutputAvailable(config.outputRate))
        || (config.highQualitySrc && config.outputRate != 44100 && (!config.exclusiveInput || !config.exclusiveOutput))
        || (!config.asioCaptureInput && config.captureId.empty()) || (!asio && (config.renderId.empty() || config.captureId == config.renderId))
        || !transport::supportedSampleRate(config.outputRate) || config.outputPeriodFrames == 0 || config.outputPeriodFrames > 8192
        || config.timingTraceSeconds > 128
        || transport::acquire(channel.input.write) != 0 || transport::acquire(channel.output.write) != 0
        || channel.signature != transport::magic
        || channel.protocol != transport::version || channel.bytes != sizeof(transport::Shared)
        || channel.sampleRate != config.outputRate
        || (preparing && (!canPrepareBeforeWorker(config) || !state->workerPreparedEvent.handle))
        || (!preparing && (transport::acquire(channel.ready) != 1 || channel.preparedSampleRate != config.outputRate
            || !transport::validPreparedContract(transport::preparedContract(channel))))
        || !state->stopEvent.handle || !state->setupEvent.handle || !state->renderStartedEvent.handle) return false;
    state->config = config;
    if ((!preparing && !state->pipeline.prepare(channel, config.workerQuanta, config.outputRate, inputReady))
        || !state->startupFade.prepare(config.outputRate)) return false;
    state->stopFade.prepare(config.outputRate);
    state->pendingStartupWorker = preparing ? &channel : nullptr;
    state->pendingStartupInputReady = preparing ? inputReady : nullptr;
    state->workerPrepared.store(!preparing, std::memory_order_relaxed);
    if (preparing) ResetEvent(state->workerPreparedEvent.handle);
    state->deadlineTiming = {};
    state->previousSubmissionTick = state->longestSubmissionGap = 0;
    state->submissionIntervals = state->totalSubmissionTicks = 0;
    state->inputQueueObservations = 0;
    state->inputQueueTotalFrames = state->inputQueueMaxFrames = 0;
    state->captureTimingThreadId = state->renderTimingThreadId = 0;
    wchar_t timingOption[2]{};
    state->deadlineTiming.enabled = GetEnvironmentVariableW(L"AURA_WORKER_TIMING", timingOption, 2) == 1 && timingOption[0] == L'1';
    if (state->deadlineTiming.enabled)
    {
        LARGE_INTEGER frequency{};
        if (QueryPerformanceFrequency(&frequency)) state->deadlineTiming.frequency = frequency.QuadPart;
    }
    if (!preparing) state->pipeline.enableTiming(state->deadlineTiming.enabled && state->deadlineTiming.frequency > 0);
    state->captureTiming = {};
    state->captureServiceTimerFailure = {};
    state->sourceStarvationRequestQpc = 0;
    state->captureTiming.enabled = state->deadlineTiming.enabled && state->deadlineTiming.frequency > 0;
    if (!state->serviceHistory.prepare(state->captureTiming.enabled, config.timingTraceSeconds != 0)) return false;
    state->capturePcm.reset();
    wchar_t pcmOption[2]{};
    if (state->captureTiming.enabled && GetEnvironmentVariableW(L"AURA_CAPTURE_RECOVERY_PCM", pcmOption, 2) == 1
        && pcmOption[0] == L'1')
    {
        try { state->capturePcm = std::make_unique<transport::CaptureRecoveryPcm>(); }
        catch (...) { return false; }
    }
    state->graphSubmitted = 0;
    ResetEvent(state->stopEvent.handle); ResetEvent(state->setupEvent.handle);
    ResetEvent(state->renderStartedEvent.handle);
    state->stopping = false; state->capturePrepared = false;
    state->renderArmed.store(false, std::memory_order_release);
    state->stopCapture = false; state->drainCompleted = false;
    state->captureError = 0; state->renderError = 0;
    state->outputDuckingError.store(0, std::memory_order_relaxed);
    state->outputDuckingState.store(OutputDuckingState::notAttempted, std::memory_order_release);
    state->startupOutputEffects.store({}, std::memory_order_release);
    state->sharedModeSlot = State::SharedModeSlot::closed;
    state->sharedModeRequest = 0;
    state->sharedModeCompleted = 0;
    state->sharedModeResult = S_OK;
    state->sharedModeBufferFrames = 0;
    state->activeRawOutput = config.rawOutput;
    state->wasapiOutputStreamLatency100ns = -1;
    state->silentPrefillEnabled.store(false, std::memory_order_relaxed);
    state->inputRate = 0; state->captureSize = 0; state->renderSize = 0; state->actualPeriod = 0;
    state->inputBits = 0; state->inputValid = 0; state->inputPeriod = 0;
    state->inputChannels = 0; state->inputChannelMask = 0;
    state->inputFloat = false; state->inputExclusive = false;
    state->outputClientRate = 0;
    state->asioOutputLatency = 0; state->asioOutputLatencyKnown = false;
    state->asioInputLatency = 0; state->asioInputLatencyKnown = false; state->asioInputPadding = 0; state->asioAcceptedInput = 0;
    state->asioMinFrames = 0; state->asioMaxFrames = 0; state->asioPreferredFrames = 0;
    state->asioGranularity = 0; state->asioNativeType = -1;
    state->discontinuitiesAfterRenderStart = 0; state->timestampErrors = 0; state->misses = 0; state->dropped = 0;
    state->candidateMisses = 0; state->candidateDropped = 0;
    state->stoppedOnActiveDeadline = false;
    state->sharedWriteDeferrals = 0;
    state->discontinuitiesBeforeRenderStart = 0;
    state->firstCapturePacketDiscontinuity = -1;
    state->clipped = 0; state->conversionFailures = 0;
    state->outputBits = 0; state->outputValid = 0; state->outputFloat = false; state->outputDither = false;
    state->keepAliveError = 0; state->keepAliveSize = 0; state->keepAliveSubmitted = 0;
    state->emptyCapturePolls = 0; state->captureProgressTimeouts = 0; state->keepAliveRunning = false;
    state->sharedCaptureTimedPolls = 0; state->sharedCaptureTimedFrames = 0; state->sharedCaptureEmptyTimedPolls = 0;
    state->capturePhase = Phase::starting; state->renderPhase = Phase::starting;
    state->captureStarted = false; state->renderStarted = false; state->keepAliveStarted = false;
    state->submittedDsp = 0; state->externalFault = 0; state->drainRequested = false;
    state->captureSignalEnergy = 0; state->renderSignalEnergy = 0;
    state->renderSamplePeak = 0; state->renderEstimatedPeak = 0;
    state->renderLatestOverloadPeak = 0;
    state->renderPeakObserved = false; state->renderPeakValid = false;
    state->lastClippingTick = 0; state->lastEstimatedOverloadTick = 0;
    state->captureSignalFrames = 0; state->renderSignalFrames = 0;
    state->renderEncodedSignalFrames = 0;
    state->captureTestToneFrames = 0;
    state->renderTestToneFrames = 0;
    for (auto& end : state->renderTestIsolatedEnd) end = 0;
    state->captureTestObservedFrames = 0; state->captureTestPeakFrames = 0;
    for (auto& end : state->captureTestIsolatedEnd) end = 0;
    state->captureRecoveries = 0; state->captureConcealedFrames = 0; state->captureWaveformConcealedFrames = 0;
    state->resetCaptureFault();
    state->trace = TimingTrace{};
    state->trace.prepare(config.timingTraceSeconds, config.outputRate);
    state->outputLineage = transport::OutputLineage{};
    state->outputLineage.prepare(config.timingTraceSeconds, config.outputRate);
    if (!preparing) state->pipeline.enableIdentity(state->outputLineage.enabled);
    state->startupOccupancy.prepare(config.timingTraceSeconds != 0, config.outputRate);
    try
    {
        if (!config.asioCaptureInput) state->captureThread = std::thread([this] {
            if (state->deadlineTiming.enabled)
            {
                state->captureTimingThreadId = GetCurrentThreadId();
                SetThreadDescription(GetCurrentThread(), L"YourRack WASAPI capture");
            }
            captureMain();
        });
        state->renderThread = std::thread([this] {
            if (state->deadlineTiming.enabled) state->renderTimingThreadId = GetCurrentThreadId();
            renderMain();
        });
    }
    catch (...) { stop(); return false; }
    return true; // Asynchronous startup; errors must be checked in diagnostics.
}
bool WasapiBackend::completeWorkerPreparation() noexcept
{
    auto& s = *state;
    if (!s.pendingStartupWorker || s.workerPrepared.load(std::memory_order_relaxed)
        || !s.pipeline.prepare(*s.pendingStartupWorker, s.config.workerQuanta, s.config.outputRate, s.pendingStartupInputReady))
        return false;
    s.pipeline.enableTiming(s.deadlineTiming.enabled && s.deadlineTiming.frequency > 0);
    s.pipeline.enableIdentity(s.outputLineage.enabled);
    s.workerPrepared.store(true, std::memory_order_release);
    return SetEvent(s.workerPreparedEvent.handle) != FALSE;
}
void WasapiBackend::stop()
{
    state->stopping = true; SetEvent(state->stopEvent.handle); SetEvent(state->setupEvent.handle);
    if (state->captureThread.joinable()) state->captureThread.join();
    if (state->renderThread.joinable()) state->renderThread.join();
    if (state->capturePhase.load() == Phase::starting) state->capturePhase = Phase::stopped;
    if (state->renderPhase.load() == Phase::starting) state->renderPhase = Phase::stopped;
}
WasapiBackend::TimingTraceReport WasapiBackend::exportTimingTrace(const std::wstring& routeDirectory) const
{
    const auto& s = *state;
    TimingTraceReport report;
    report.requested = s.config.timingTraceSeconds != 0;
    if (!report.requested) return report;
    // Counts and PCM are single-writer data, safe to inspect only after joins.
    if (s.captureThread.joinable() || s.renderThread.joinable())
    { report.error = ERROR_BUSY; return report; }
    const auto& t = s.trace;
    report.flags = t.inputFlags | t.outputFlags | t.clockFlags;
    report.preparationError = t.preparationError;
    report.inputFrames = t.inputFrames; report.outputFrames = t.outputFrames;
    report.capturePackets = t.captureCount; report.renderPackets = t.renderCount;
    report.clockObservations = t.clockCount;
    if (routeDirectory.empty()) { report.error = ERROR_INVALID_PARAMETER; return report; }
    s.startupOccupancy.save(routeDirectory, s.inputRate.load(), s.config.outputRate,
        s.clock.metadata(), s.clock.diagnostics(), t, s.captureError.load(), s.renderError.load());
    const auto& source = s.clock.metadata();
    report.lineageError = transport::saveOutputLineage(s.outputLineage, routeDirectory,
        source.rawInputRate, source.clockInputRate, source.fixedSrcActive);
    report.lineageSaved = report.lineageError == ERROR_SUCCESS;
    try
    {
        const auto destination = std::filesystem::path(routeDirectory) / L"timing-trace.bin";
        const HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) { report.error = GetLastError(); return report; }
        struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
        auto write = [&](const void* data, size_t bytes) -> bool
        {
            const auto* next = static_cast<const std::byte*>(data);
            while (bytes)
            {
                const auto chunk = static_cast<DWORD>(std::min<size_t>(bytes, 1024 * 1024));
                DWORD written = 0;
                if (!WriteFile(file, next, chunk, &written, nullptr) || written != chunk)
                { report.error = GetLastError(); if (!report.error) report.error = ERROR_WRITE_FAULT; return false; }
                next += chunk; bytes -= chunk;
            }
            return true;
        };
        std::array<std::byte, 128> header{};
        const char magic[] = "AURATIM1";
        std::memcpy(header.data(), magic, 8);
        size_t at = 8;
        auto field = [&](uint64_t value, size_t bytes)
        {
            for (size_t i = 0; i < bytes; ++i) header[at++] = std::byte((value >> (i * 8)) & 0xff);
        };
        for (const auto value : {uint32_t(1), uint32_t(header.size()), uint32_t(2), s.config.timingTraceSeconds,
            s.inputRate.load(), s.config.outputRate, report.flags}) field(value, 4);
        field(static_cast<uint32_t>(s.captureError.load()), 4);
        field(static_cast<uint32_t>(s.renderError.load()), 4);
        field(static_cast<uint32_t>(t.frequencyResult), 4);
        for (const auto value : {t.frequency, t.inputFrames, t.outputFrames, uint64_t(t.captureCount),
            uint64_t(t.renderCount), uint64_t(t.clockCount), t.accepted, t.released, t.initialSilent}) field(value, 8);
        field(static_cast<uint32_t>(t.preparationError), 4); field(0, 4);
        if (at != header.size()) { report.error = ERROR_INVALID_DATA; return report; }
        if (!write(header.data(), header.size())
            || !write(t.captures.data(), t.captureCount * sizeof(TimingTrace::Capture))
            || !write(t.renders.data(), t.renderCount * sizeof(TimingTrace::Render))
            || !write(t.clocks.data(), t.clockCount * sizeof(TimingTrace::Clock))
            || !write(t.input.data(), size_t(t.inputFrames) * 2 * sizeof(float))
            || !write(t.output.data(), size_t(t.outputFrames) * 2 * sizeof(float))) return report;
        if (!FlushFileBuffers(file)) { report.error = GetLastError(); return report; }
        report.saved = true;
    }
    catch (...) { report.error = ERROR_NOT_ENOUGH_MEMORY; }
    return report;
}
bool WasapiBackend::deadlineTimingEnabled() const noexcept { return state->deadlineTiming.enabled; }
WasapiBackend::SubmissionCadence WasapiBackend::submissionCadence() const noexcept
{
    const auto& s = *state;
    if (s.renderThread.joinable() || s.deadlineTiming.frequency <= 0 || s.submissionIntervals == 0) return {};
    const double msPerTick = 1000.0 / double(s.deadlineTiming.frequency);
    return {s.submissionIntervals, double(s.totalSubmissionTicks) * msPerTick / double(s.submissionIntervals),
        double(s.longestSubmissionGap) * msPerTick};
}
WasapiBackend::InputQueueTiming WasapiBackend::inputQueueTiming() const noexcept
{
    const auto& s = *state;
    if (s.renderThread.joinable() || !s.inputQueueObservations) return {};
    const auto rate = s.clock.metadata().clockInputRate;
    if (!rate) return {};
    const double msPerFrame = 1000.0 / rate;
    return {s.inputQueueObservations, s.inputQueueTotalFrames * msPerFrame / double(s.inputQueueObservations),
        s.inputQueueMaxFrames * msPerFrame};
}
DWORD WasapiBackend::exportDeadlineTiming(const std::wstring& routeDirectory, uint32_t workerPid, uint32_t alternateWorkerPid) const
{
    const auto& s = *state;
    if (!s.deadlineTiming.enabled) return ERROR_SUCCESS;
    if (s.captureThread.joinable() || s.renderThread.joinable()) return ERROR_BUSY;
    if (routeDirectory.empty()) return ERROR_INVALID_PARAMETER;
    try
    {
        const auto& t = s.deadlineTiming; const auto& m = t.firstMiss;
        std::ostringstream json;
        auto number = [&](auto value) { json << '"' << value << '"'; };
        auto boolean = [&](bool value) { json << (value ? "true" : "false"); };
        json << "{\"ownerPid\":" << GetCurrentProcessId() << ",\"workerPid\":" << workerPid
            << ",\"captureThreadId\":" << s.captureTimingThreadId << ",\"renderThreadId\":" << s.renderTimingThreadId
            << ",\"alternateWorkerPid\":" << alternateWorkerPid << ",\"outputRate\":" << s.config.outputRate
            << ",\"reserveQuanta\":" << s.config.workerQuanta;
        const auto sourceMetadata = s.config.asioCaptureInput ? CaptureClockBridge::Metadata{} : s.clock.metadata();
        if (s.config.asioCaptureInput)
            json << ",\"inputSource\":\"asio-duplex\",\"inputPaddingFrames\":" << s.asioInputPadding.load()
                << ",\"acceptedNativeInputFrames\":" << s.asioAcceptedInput.load();
        if (sourceMetadata.fixedSrcActive)
            json << ",\"schemaVersion\":2,\"fixedSrcActive\":true,\"rawInputRate\":" << sourceMetadata.rawInputRate
                << ",\"sourceInputRate\":" << sourceMetadata.clockInputRate
                << ",\"fixedFirstRaw\":" << sourceMetadata.firstOutputRequiredRawFrames
                << ",\"fixedReadyRawPrefix\":" << sourceMetadata.readyPrefixRawFrames
                << ",\"requiredRawTargetFrames\":" << sourceMetadata.requiredRawTargetFrames
                << ",\"rawPacketReserveFrames\":" << sourceMetadata.rawPacketReserveFrames
                << ",\"captureFrameUnits\":\"raw-input\",\"sourceFrameUnits\":\"clock-input\"";
        json << ",\"qpcFrequency\":"; number(t.frequency);
        json << ",\"frozenAtDeadline\":"; boolean(t.frozen);
        json << ",\"callbackTotal\":"; number(t.callbackTotal);
        json << ",\"quantumTotal\":"; number(t.quantumTotal);
        json << ",\"callbackCapacity\":" << t.callbackCapacity << ",\"quantumCapacity\":" << t.quantumCapacity;
        json << ",\"callbacksTruncated\":"; boolean(t.callbackTotal > t.callbackCapacity);
        json << ",\"quantaTruncated\":"; boolean(t.quantumTotal > t.quantumCapacity);
        json << ",\"firstMiss\":{\"present\":"; boolean(m.present);
        json << ",\"candidate\":"; boolean(m.candidate);
        json << ",\"inputSequence\":"; number(m.inputSequence);
        json << ",\"expectedSequence\":"; number(m.expectedSequence);
        json << ",\"graphRequest\":"; number(m.graphRequest);
        json << ",\"checkBeginQpc\":"; number(m.checkBeginQpc);
        json << ",\"checkEndQpc\":"; number(m.checkEndQpc);
        json << ",\"inputPushAfterQpc\":"; number(m.inputPushQpc);
        json << ",\"inputRead\":" << m.inputRead << ",\"inputWrite\":" << m.inputWrite
            << ",\"outputRead\":" << m.outputRead << ",\"outputWrite\":" << m.outputWrite
            << ",\"ready\":" << m.ready << ",\"stop\":" << m.stop << ",\"active\":" << m.active;
        json << ",\"hasOutputHead\":"; boolean(m.hasOutputHead);
        json << ",\"outputHeadSequence\":"; number(m.outputHeadSequence);
        json << ",\"foundOutput\":"; boolean(m.foundOutput);
        json << ",\"resultCount\":" << m.resultCount << ",\"resultFlags\":" << m.resultFlags << "},\"recentCallbacks\":[";
        for (uint32_t i = 0; i < t.callbackCount(); ++i)
        {
            const auto& r = t.oldestCallback(i);
            json << (i ? "," : "") << "{\"callback\":"; number(r.callback);
            json << ",\"frames\":" << r.frames << ",\"waitBeginQpc\":"; number(r.waitBeginQpc);
            json << ",\"wakeQpc\":"; number(r.wakeQpc);
            json << ",\"bufferQpc\":"; number(r.bufferQpc);
            json << ",\"releaseAfterQpc\":"; number(r.releaseQpc);
            json << ",\"clock\":{\"queried\":"; boolean(r.clock.queried);
            json << ",\"position\":"; number(r.clock.position);
            json << ",\"frequency\":"; number(r.clock.frequency);
            json << ",\"deviceQpc100ns\":"; number(r.clock.deviceQpc100ns);
            json << ",\"result\":" << r.clock.result << "}}";
        }
        json << "],\"recentQuanta\":[";
        for (uint32_t i = 0; i < t.quantumCount(); ++i)
        {
            const auto& r = t.oldestQuantum(i);
            json << (i ? "," : "") << "{\"callback\":"; number(r.callback);
            json << ",\"inputSequence\":"; number(r.inputSequence);
            json << ",\"frameOffset\":" << r.frameOffset << ",\"beginQpc\":"; number(r.beginQpc);
            json << ",\"inputPushAfterQpc\":"; number(r.inputPushQpc);
            json << ",\"endQpc\":"; number(r.endQpc);
            json << ",\"processedOutput\":"; boolean(r.processedOutput);
            json << ",\"drain\":"; boolean(r.drain); json << '}';
        }
        const auto& capture = s.captureTiming;
        json << "],\"captureTiming\":{\"enabled\":"; boolean(capture.enabled);
        json << ",\"frozenAtCaptureFault\":"; boolean(capture.frozen);
        constexpr const char* timerFailureStages[]{"none", "create", "arm"};
        json << ",\"serviceTimerFailure\":{\"stage\":\""
            << timerFailureStages[static_cast<unsigned>(s.captureServiceTimerFailure.stage)]
            << "\",\"error\":" << s.captureServiceTimerFailure.error << '}';
        json << ",\"total\":"; number(capture.total);
        json << ",\"capacity\":" << capture.capacity << ",\"truncated\":"; boolean(capture.total > capture.capacity);
        json << ",\"records\":[";
        const auto writeCaptureRecord = [&](const transport::CaptureTimingTail::Record& r)
        { transport::writeCaptureTimingRecord(json, r); };
        for (uint32_t i = 0; i < capture.count(); ++i) { if (i) json << ','; writeCaptureRecord(capture.oldest(i)); }
        const auto& recovery = capture.firstRecovery;
        json << "],\"firstRecovery\":{\"present\":"; boolean(recovery.present);
        json << ",\"anchored\":"; boolean(recovery.anchored);
        json << ",\"timestampValid\":"; boolean(recovery.timestampValid);
        json << ",\"expectedPosition\":"; number(recovery.expectedPosition);
        json << ",\"devicePosition\":"; number(recovery.devicePosition);
        json << ",\"missingFrames\":" << recovery.missingFrames << ",\"packetFrames\":" << recovery.packetFrames
            << ",\"packetFlags\":" << recovery.packetFlags << ",\"precedingCount\":" << recovery.precedingCount
            << ",\"followingCount\":" << recovery.count - recovery.precedingCount
            << ",\"followingWindowComplete\":"; boolean(recovery.present && recovery.count == recovery.precedingCount + capture.capacity / 2);
        json << ",\"records\":[";
        for (uint32_t i = 0; i < recovery.count; ++i) { if (i) json << ','; writeCaptureRecord(recovery.records[i]); }
        json << "]}},\"capturePcm\":{\"enabled\":"; boolean(s.capturePcm != nullptr);
        if (s.capturePcm)
        {
            const auto& p = *s.capturePcm;
            json << ",\"present\":"; boolean(p.present);
            json << ",\"complete\":"; boolean(p.complete());
            json << ",\"beforeFrames\":" << p.beforeFrames << ",\"afterFrames\":" << p.afterFrames
                << ",\"beforeCapacity\":" << p.beforeCapacity << ",\"afterCapacity\":" << p.afterCapacity
                << ",\"firstGapFrames\":" << p.firstGapFrames << ",\"metadataTruncated\":"; boolean(p.metadataTruncated);
            json << ",\"sourceIncomplete\":"; boolean(p.sourceIncomplete);
            json << ",\"file\":\"" << (p.present ? "first-recovery-pcm.bin" : "")
                << "\",\"encoding\":\"IEEE-float32-little-endian-interleaved-stereo\",\"inputRate\":" << s.inputRate.load()
                << ",\"sections\":[\"before-raw\",\"first-replacement-gap\",\"after-raw\",\"after-capture-concealment\"]"
                << ",\"packets\":[";
            for (uint32_t i = 0; i < p.packetCount; ++i)
            {
                if (i) json << ',';
                const auto& packet = p.packets[i];
                json << "{\"position\":"; number(packet.position);
                json << ",\"deviceQpc100ns\":"; number(packet.deviceQpc100ns);
                json << ",\"frames\":" << packet.frames << ",\"flags\":" << packet.flags
                    << ",\"missingFrames\":" << packet.missingFrames << ",\"offset\":" << packet.offset
                    << ",\"storedFrames\":" << packet.storedFrames << ",\"timestampValid\":"; boolean(packet.timestampValid);
                json << '}';
            }
            json << "],\"claimLimit\":\"Only successfully published capture packets. Raw is stereo after codec decode and selected channel conversion, before concealment; concealed is before SRC and plugin DSP. Neither preserves native multichannel PCM. Missing samples are not reconstructed. Later gaps are in packet metadata, not the raw PCM timeline. Partial windows or truncated metadata cannot prove a complete event.\"";
        }
        json << "},\"claimLimit\":\"Same-host matching owner/worker/request/sequence and equal positive QPC frequency are required. QPC includes preemption. Capture deviceQpc100ns is in 100ns units, not host QPC ticks. Device position/timestamp require a successful nonempty GetBuffer and no timestamp-error flag; failed or empty calls do not establish packet timing. Wait result is the raw Win32 code: stop index0, capture1, optional keep-alive2, then optional loopback service timer at index2 without keep-alive or3 with it; timer wake is not capture progress. Outer wait includes timer arming and wrapper work; waitCalls brackets the original arm and native wait separately and still includes preemption. sourceFeed records only original calls and their padding observations, not actual endpoint underrun proof. Uncalled stages are absent, and zero or unordered QPC is invalid timing. Additional records reduce time coverage of fixed-count windows. Per-wait serviceTimerArmed means successfully armed and included, not timely expiry; serviceTimerFailure retains the first create/arm stage and original Win32 error. Other capture results are HRESULTs. First nonstartup recovery retains up to32 preceding records through its successful publication plus the next32; an incomplete following window is explicitly marked. Ordinary capture tail freezes at capture failure only; render-only faults retain its final tail. Input-push-after and release-after follow publication, not exact instants. Order output publication against the deadline only when worker push-begin/after and check-begin/end brackets do not overlap. Ring indices and state are independent observations after the check. Fixed tails may truncate: require the expected worker sequence to be present. No isolated scheduler-delay, acoustic or guaranteed-deadline claim.\"}";
        const auto bytes = json.str();
        static_assert(64 * 1024 + 2 * transport::CaptureTimingTail::capacity * 1024
            <= transport::deadlineDiagnosticJsonLimit);
        if (bytes.size() > transport::deadlineDiagnosticJsonLimit) return ERROR_BUFFER_OVERFLOW;
        if (s.capturePcm && s.capturePcm->present)
        {
            const auto& p = *s.capturePcm;
            std::vector<std::byte> pcm;
            pcm.reserve(64 + size_t(p.beforeFrames + p.firstGapFrames + p.afterFrames * 2) * 8);
            for (const char ch : std::string("AURAPCM1")) pcm.push_back(std::byte(ch));
            auto field = [&](uint64_t value, unsigned width)
            { for (unsigned i = 0; i < width; ++i) pcm.push_back(std::byte((value >> (i * 8)) & 255)); };
            for (const auto value : {uint32_t(1), uint32_t(64), uint32_t(2), s.inputRate.load(),
                 p.beforeFrames, p.afterFrames, p.firstGapFrames, p.packetCount}) field(value, 4);
            field(p.expectedPosition, 8); field(p.devicePosition, 8);
            field(p.anchored ? 1 : 0, 4); field((p.metadataTruncated ? 1u : 0u) | (p.sourceIncomplete ? 2u : 0u), 4);
            if (pcm.size() != 64) return ERROR_INVALID_DATA;
            auto samples = [&](const auto& channels, uint32_t frames)
            {
                for (uint32_t i = 0; i < frames; ++i)
                    for (int c = 0; c < 2; ++c) field(std::bit_cast<uint32_t>(channels[c][i]), 4);
            };
            samples(p.before, p.beforeFrames); samples(p.firstGap, p.firstGapFrames);
            samples(p.raw, p.afterFrames); samples(p.concealed, p.afterFrames);
            const auto pcmPath = std::filesystem::path(routeDirectory) / L"first-recovery-pcm.bin";
            const HANDLE pcmFile = CreateFileW(pcmPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (pcmFile == INVALID_HANDLE_VALUE) return GetLastError();
            struct ClosePcm { HANDLE file; ~ClosePcm() { CloseHandle(file); } } closePcm{pcmFile};
            DWORD pcmWritten = 0;
            if (!WriteFile(pcmFile, pcm.data(), static_cast<DWORD>(pcm.size()), &pcmWritten, nullptr)
                || pcmWritten != pcm.size())
            { const auto error = GetLastError(); return error ? error : ERROR_WRITE_FAULT; }
            if (!FlushFileBuffers(pcmFile)) return GetLastError();
        }
        const auto destination = std::filesystem::path(routeDirectory) / L"render-deadline-timing.json";
        const HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
        DWORD written = 0;
        if (!WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) || written != bytes.size())
        { const auto error = GetLastError(); return error ? error : ERROR_WRITE_FAULT; }
        if (!FlushFileBuffers(file)) return GetLastError();
        // The original evidence is durable before this optional companion is
        // allocated or written. A companion failure is explicit, never erases
        // the original file, and occurs only after both audio threads joined.
        const auto& sourceWindow = t.firstSourceStarvation;
        const auto& sourceCapture = capture.firstSourceStarvation;
        constexpr size_t sourceJsonLimit = transport::sourceDiagnosticJsonLimit;
        // Conservative per-record text bounds, including 20-digit integers,
        // field names and punctuation; the remaining 4 KiB covers metadata.
        static_assert(transport::SourceStarvationRenderWindow::callbackCapacity * 256
            + transport::SourceStarvationRenderWindow::quantumCapacity * 384
            + transport::CaptureTimingTail::SourceStarvationWindow::capacity * 1024 + 4096 <= sourceJsonLimit);
        std::ostringstream source;
        source << std::setprecision(17);
        auto sourceNumber = [&](auto value) { source << '"' << value << '"'; };
        auto sourceBoolean = [&](bool value) { source << (value ? "true" : "false"); };
        auto sourceQuantum = [&](const transport::RenderQuantumTiming& r)
        {
            source << "{\"callback\":"; sourceNumber(r.callback);
            source << ",\"inputSequence\":"; sourceNumber(r.inputSequence);
            source << ",\"frameOffset\":" << r.frameOffset << ",\"beginQpc\":"; sourceNumber(r.beginQpc);
            source << ",\"inputPushAfterQpc\":"; sourceNumber(r.inputPushQpc);
            source << ",\"endQpc\":"; sourceNumber(r.endQpc);
            source << ",\"processedOutput\":"; sourceBoolean(r.processedOutput);
            source << ",\"drain\":"; sourceBoolean(r.drain); source << '}';
        };
        source << "{\"enabled\":"; sourceBoolean(t.enabled && t.frequency > 0);
        source << ",\"present\":"; sourceBoolean(sourceWindow.present);
        source << ",\"qpcUnavailableAtFirstShortage\":"; sourceBoolean(sourceWindow.qpcUnavailable);
        source << ",\"ownerPid\":" << GetCurrentProcessId() << ",\"workerPid\":" << workerPid
            << ",\"alternateWorkerPid\":" << alternateWorkerPid << ",\"qpcFrequency\":"; sourceNumber(t.frequency);
        source << ",\"inputRate\":" << s.inputRate.load() << ",\"outputRate\":" << s.config.outputRate
            << ",\"actualPeriodFrames\":" << s.actualPeriod.load() << ",\"renderBufferFrames\":" << s.renderSize.load()
            << ",\"captureBufferFrames\":" << s.captureSize.load() << ",\"reserveQuanta\":" << s.config.workerQuanta;
        if (sourceMetadata.fixedSrcActive)
            source << ",\"schemaVersion\":2,\"fixedSrcActive\":true,\"rawInputRate\":" << sourceMetadata.rawInputRate
                << ",\"sourceInputRate\":" << sourceMetadata.clockInputRate
                << ",\"fixedFirstRaw\":" << sourceMetadata.firstOutputRequiredRawFrames
                << ",\"fixedReadyRawPrefix\":" << sourceMetadata.readyPrefixRawFrames
                << ",\"requiredRawTargetFrames\":" << sourceMetadata.requiredRawTargetFrames
                << ",\"rawPacketReserveFrames\":" << sourceMetadata.rawPacketReserveFrames
                << ",\"captureFrameUnits\":\"raw-input\",\"sourceFrameUnits\":\"clock-input\"";
        const auto& observation = sourceWindow.observation;
        source << ",\"observation\":{\"underruns\":"; sourceNumber(observation.underruns);
        source << ",\"insertedOutputFrames\":"; sourceNumber(observation.insertedFrames);
        source << ",\"recoveryEpisodes\":"; sourceNumber(observation.episodes);
        source << ",\"producerPushedFrames\":"; sourceNumber(observation.pushedFrames);
        source << ",\"renderedFrames\":"; sourceNumber(observation.renderedFrames);
        source << ",\"deadlineMisses\":"; sourceNumber(observation.deadlineMisses);
        source << ",\"lateDropped\":"; sourceNumber(observation.lateDropped);
        source << ",\"clockStatus\":" << observation.clockStatus << ",\"targetFrames\":" << observation.targetFrames
            << ",\"capacityFrames\":" << observation.capacityFrames << ",\"filterLookaheadInputFrames\":" << observation.filterLookahead;
        source << ",\"consumerAvailableInputFrames\":"; sourceNumber(observation.availableInputFrames);
        source << ",\"committedCorrectionPpm\":"; sourceNumber(observation.committedCorrectionPpm);
        source << ",\"eventQuantum\":"; sourceQuantum(observation.quantum);
        source << "},\"renderWindow\":{\"callbackCapacity\":" << sourceWindow.callbackCapacity
            << ",\"quantumCapacity\":" << sourceWindow.quantumCapacity
            << ",\"callbacksThroughEvent\":" << sourceWindow.precedingCallbacks
            << ",\"quantaThroughEvent\":" << sourceWindow.precedingQuanta
            << ",\"followingCallbacks\":" << sourceWindow.callbackCount - sourceWindow.precedingCallbacks
            << ",\"followingQuanta\":" << sourceWindow.quantumCount - sourceWindow.precedingQuanta;
        source << ",\"precedingCallbacksTruncated\":"; sourceBoolean(sourceWindow.precedingCallbacksTruncated);
        source << ",\"precedingQuantaTruncated\":"; sourceBoolean(sourceWindow.precedingQuantaTruncated);
        source << ",\"followingWindowComplete\":"; sourceBoolean(sourceWindow.complete());
        bool releasesComplete = sourceWindow.present;
        for (uint32_t i = 0; i < sourceWindow.callbackCount; ++i)
            releasesComplete &= sourceWindow.callbacks[i].releaseQpc > 0;
        source << ",\"retainedReleaseQpcsAvailable\":"; sourceBoolean(releasesComplete);
        source << ",\"callbacks\":[";
        for (uint32_t i = 0; i < sourceWindow.callbackCount; ++i)
        {
            const auto& r = sourceWindow.callbacks[i];
            source << (i ? "," : "") << "{\"callback\":"; sourceNumber(r.callback);
            source << ",\"frames\":" << r.frames << ",\"waitBeginQpc\":"; sourceNumber(r.waitBeginQpc);
            source << ",\"wakeQpc\":"; sourceNumber(r.wakeQpc);
            source << ",\"bufferQpc\":"; sourceNumber(r.bufferQpc);
            source << ",\"releaseAfterQpc\":"; sourceNumber(r.releaseQpc); source << '}';
        }
        source << "],\"quanta\":[";
        for (uint32_t i = 0; i < sourceWindow.quantumCount; ++i)
        { if (i) source << ','; sourceQuantum(sourceWindow.quanta[i]); }
        const auto requestedQpc = s.sourceStarvationRequestQpc.load(std::memory_order_acquire);
        source << "]},\"captureWindow\":{\"enabled\":"; sourceBoolean(capture.enabled);
        source << ",\"present\":"; sourceBoolean(sourceCapture.present);
        source << ",\"requestUnfulfilled\":"; sourceBoolean(sourceWindow.present && !sourceCapture.present);
        source << ",\"requestedQpc\":"; sourceNumber(requestedQpc);
        source << ",\"observedQpc\":"; sourceNumber(sourceCapture.observedQpc);
        source << ",\"detectionLagTicks\":";
        if (sourceCapture.present) sourceNumber(sourceCapture.observedQpc - sourceCapture.requestedQpc); else source << "null";
        source << ",\"capacity\":" << sourceCapture.capacity << ",\"recordsBeforeObservation\":" << sourceCapture.precedingCount
            << ",\"recordsAppendedAfterObservation\":" << sourceCapture.count - sourceCapture.precedingCount;
        source << ",\"precedingRecordsTruncated\":"; sourceBoolean(sourceCapture.precedingTruncated);
        source << ",\"followingWindowComplete\":"; sourceBoolean(sourceCapture.complete());
        source << ",\"frozenAtCaptureFault\":"; sourceBoolean(capture.frozen);
        source << ",\"records\":[";
        for (uint32_t i = 0; i < sourceCapture.count; ++i)
        {
            const auto& r = sourceCapture.records[i];
            if (i) source << ',';
            transport::writeCaptureTimingRecord(source, r);
        }
        source << "]},\"claimLimit\":\"First observed SRC underrun only. Event QPC brackets the whole render quantum including pipeline work, not the exact SRC preflight. Consumer available-input is the shortage observation; producer totals and status are independent atomic observations, not a coherent snapshot or private source cursor. Correction is committed state, not the rejected next ratio. Render preceding records include the event quantum and unfinished callback. Request QPC is the quantum-end anchor, not the atomic store instant. Capture copies its own tail when it observes the request: observer lag may exclude the event, and appended records may have begun before observation. Complete means fixed following record counts only; inspect QPC coverage, missing release timestamps and truncation. Device QPC is in 100ns units, not host ticks. No event worker process window, isolated scheduling cause, acoustic or root-cause claim. No PCM or endpoint identity retained.\"}";
        const auto sourceBytes = source.str();
        if (sourceBytes.size() > sourceJsonLimit) return ERROR_BUFFER_OVERFLOW;
        const auto sourcePath = std::filesystem::path(routeDirectory) / L"source-starvation-timing.json";
        const HANDLE sourceFile = CreateFileW(sourcePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (sourceFile == INVALID_HANDLE_VALUE) return GetLastError();
        struct CloseSource { HANDLE file; ~CloseSource() { CloseHandle(file); } } closeSource{sourceFile};
        DWORD sourceWritten = 0;
        if (!WriteFile(sourceFile, sourceBytes.data(), static_cast<DWORD>(sourceBytes.size()), &sourceWritten, nullptr)
            || sourceWritten != sourceBytes.size())
        { const auto error = GetLastError(); return error ? error : ERROR_WRITE_FAULT; }
        if (!FlushFileBuffers(sourceFile)) return GetLastError();
        // Preserve both legacy exports before a new companion can fail.
        {
            transport::CaptureServiceHistory::Context context;
            context.ownerPid = GetCurrentProcessId(); context.workerPid = workerPid; context.alternateWorkerPid = alternateWorkerPid;
            context.captureThreadId = s.captureTimingThreadId; context.renderThreadId = s.renderTimingThreadId;
            context.rawInputRate = s.inputRate.load(); context.clockInputRate = sourceMetadata.clockInputRate;
            context.outputRate = static_cast<uint32_t>(s.config.outputRate);
            context.hostQpcFrequency = s.deadlineTiming.frequency; context.fixedSrcActive = sourceMetadata.fixedSrcActive;
            context.wasapiRender = s.config.outputBackend == OutputBackend::wasapi;
            std::ostringstream serviceJson;
            transport::writeCaptureServiceHistory(serviceJson, s.serviceHistory, context);
            const auto serviceBytes = serviceJson.str();
            if (serviceBytes.size() > s.serviceHistory.jsonByteLimit()) return ERROR_BUFFER_OVERFLOW;
            const auto servicePath = std::filesystem::path(routeDirectory) / L"capture-service-history.json";
            const HANDLE serviceFile = CreateFileW(servicePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (serviceFile == INVALID_HANDLE_VALUE) return GetLastError();
            Close serviceClose{serviceFile}; DWORD serviceWritten = 0;
            if (!WriteFile(serviceFile, serviceBytes.data(), static_cast<DWORD>(serviceBytes.size()), &serviceWritten, nullptr)
                || serviceWritten != serviceBytes.size())
            { const auto error = GetLastError(); return error ? error : ERROR_WRITE_FAULT; }
            if (!FlushFileBuffers(serviceFile)) return GetLastError();
        }
        return ERROR_SUCCESS;
    }
    catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}
void WasapiBackend::requestFault(int32_t error) noexcept
{
    if (!FAILED(error)) return;
    int32_t expected = 0;
    state->externalFault.compare_exchange_strong(expected, error);
    if (state->pendingStartupWorker && !state->renderStarted.load(std::memory_order_acquire))
    {
        // A failed worker cannot release the startup gate. No playback is
        // running yet, so release both device waits now.
        state->stopping = true;
        SetEvent(state->stopEvent.handle);
    }
}
void WasapiBackend::requestDrain() noexcept
{
    state->drainRequested = true;
    // Before render Start there is no hardware queue to ramp/drain. Wake both
    // startup waits immediately so an unused gate cannot cause a drain timeout.
    if (!state->renderStarted.load(std::memory_order_acquire))
    {
        state->stopping = true;
        SetEvent(state->stopEvent.handle);
    }
}
bool WasapiBackend::requestSilentPrefill(uint32_t frames) noexcept
{
    auto& s = *state;
    if (!s.silentPrefillEnabled.load(std::memory_order_acquire) || !s.acceptsSharedModeRequest()
        || !s.capturePrepared.load(std::memory_order_acquire)) return false;
    const auto plan = planWasapiRenderBuffer(s.config.exclusiveOutput, s.config.outputPeriodFrames, s.renderSize.load());
    if (!plan.burst) return false;
    const auto burst = std::max(plan.burst, s.config.outputPeriodFrames);
    const auto minimum = requiredPrefill(burst, s.inputRate.load(), s.config.outputRate);
    return minimum > 0 && frames >= minimum && s.clock.requestSilentRetarget(frames);
}
void WasapiBackend::cancelSilentPrefill() noexcept
{
    if (state->silentPrefillEnabled.load(std::memory_order_acquire)) state->clock.cancelSilentRetarget();
}
bool WasapiBackend::requestSharedOutputMode(uint64_t sequence, bool raw) noexcept
{
    auto& s = *state;
    auto slot = State::SharedModeSlot::ready;
    if (!sequence || sequence <= s.sharedModeCompleted.load(std::memory_order_acquire)
        || raw == s.activeRawOutput.load(std::memory_order_acquire) || !s.acceptsSharedModeRequest()
        || !s.sharedModeSlot.compare_exchange_strong(slot, State::SharedModeSlot::publishing)) return false;
    s.sharedModeRequest.store(sequence, std::memory_order_relaxed);
    slot = State::SharedModeSlot::publishing;
    return s.sharedModeSlot.compare_exchange_strong(slot, State::SharedModeSlot::pending);
}
bool WasapiBackend::offerGraph(transport::Shared& channel, uint64_t request, HANDLE inputReady) noexcept
{
    const auto slot = state->sharedModeSlot.load(std::memory_order_acquire);
    return slot != State::SharedModeSlot::pending && slot != State::SharedModeSlot::publishing
        && !state->stopping.load() && !state->drainRequested.load() && state->pipeline.offer(channel, request, inputReady);
}
void WasapiBackend::cancelGraph(DWORD error) noexcept { state->pipeline.cancel(error); }
bool WasapiBackend::acknowledgeGraph() noexcept { return state->pipeline.acknowledge(); }
transport::GraphHandoff::Snapshot WasapiBackend::graphStatus() const noexcept { return state->pipeline.snapshot(); }
uint64_t WasapiBackend::graphSubmittedRequest() const noexcept { return state->graphSubmitted.load(std::memory_order_acquire); }
bool WasapiBackend::prepareSyntheticGraph(const Config& config, transport::Shared& channel)
{
    // This fixture publishes one output-rate quantum per call. It supplies no
    // independent high-rate capture chronology for the fixed conversion stage.
    if (state->captureThread.joinable() || state->renderThread.joinable() || config.highQualitySrc || config.asioCaptureInput
        || (config.exclusiveInput && (config.loopback || config.stereoDownmix)) || config.inputPeriodFrames > 8192
        || (config.inputPcm24In32 && (!config.exclusiveInput || config.loopback))
        || (config.inputSampleRate && (!config.exclusiveInput || config.loopback || !transport::supportedSampleRate(config.inputSampleRate)))
        || (!config.exclusiveInput && config.inputPeriodFrames != 0)) return false;
    state->config = config; state->graphSubmitted = 0;
    const auto trackingFloor = ClockBridge::minimumTrackingTarget(config.outputRate, config.outputRate, transport::frames);
    if (!trackingFloor) return false;
    const uint32_t prefillFrames = std::max(1024u,
        (trackingFloor + transport::frames - 1) / transport::frames * transport::frames);
    if (!state->pipeline.prepare(channel, config.workerQuanta, config.outputRate)
        || !state->startupFade.prepare(config.outputRate)
        || !state->clock.prepare(config.outputRate, config.outputRate, prefillFrames, prefillFrames)) return false;
    const std::vector<float> prefill(prefillFrames, 0.0f); // Control thread, before any render callback.
    const float* input[2]{prefill.data(), prefill.data()};
    return state->clock.push(input, prefillFrames);
}
bool WasapiBackend::syntheticGraphQuantum(const float* const input[2], float* const output[2], uint64_t& request, float* const rawOutput[2])
{
    std::array<std::array<float, transport::frames>, 2> source{};
    float* bridge[2]{source[0].data(), source[1].data()};
    const float* sourced[2]{source[0].data(), source[1].data()};
    if (!state->clock.push(input, transport::frames)) return false;
    const auto result = transport::renderHandoffQuantum(state->clock, state->pipeline,
        state->externalFault.load(), 0, state->drainRequested.load(), bridge, sourced, output);
    if (rawOutput) for (int channel = 0; channel < 2; ++channel)
        std::copy_n(output[channel], transport::frames, rawOutput[channel]);
    for (uint32_t n = 0; n < transport::frames; ++n)
        state->startupFade.apply(output[0][n], output[1][n], result.processedOutput && !result.drain);
    request = result.processedOutput ? state->pipeline.outputRequest() : 0;
    return !result.drain;
}
void WasapiBackend::syntheticGraphSubmission(uint64_t request, bool succeeded)
{ if (request && succeeded) state->graphSubmitted.store(request, std::memory_order_release); }
void WasapiBackend::captureMain()
{
    auto& s = *state;
    auto recordFault = [&s](CaptureFaultStage stage, HRESULT error, CaptureFault fault = {}) noexcept
    {
        if (s.captureFaultStage.load(std::memory_order_relaxed) != CaptureFaultStage::none) return;
        fault.stage = stage; fault.error = error;
        if (!fault.inputRate) fault.inputRate = s.inputRate.load(std::memory_order_relaxed);
        // These clock loads are context, not an atomic view of the producer and consumer.
        if (s.capturePrepared.load(std::memory_order_acquire))
        {
            const auto clock = s.clock.diagnostics();
            fault.clockStatus = clock.status; fault.bufferedInputFrames = clock.bufferedInputFrames;
        }
        s.recordCaptureFault(fault);
    };
    Apartment apartment; Event event, keepAliveEvent; ComPtr<IAudioClient> client, keepAlive;
    auto body = [&]() -> HRESULT
    {
        if (FAILED(apartment.hr)) return apartment.hr;
        if (!event.handle) return HRESULT_FROM_WIN32(GetLastError());
        HRESULT hr = activate(s.config.captureId, s.config.loopback ? eRender : eCapture, client);
        if (FAILED(hr)) return hr;
        WAVEFORMATEX* mix = nullptr;
        if ((!s.config.exclusiveInput || !s.config.inputSampleRate)
            && FAILED(hr = client->GetMixFormat(&mix))) return hr;
        const std::unique_ptr<WAVEFORMATEX,decltype(&CoTaskMemFree)> ownedMix(mix,&CoTaskMemFree);
        PcmCodec::Format captureFormat;
        WAVEFORMATEXTENSIBLE exclusiveFormat{};
        const WAVEFORMATEX* captureWave = mix;
        if (s.config.exclusiveInput)
        {
            if (FAILED(hr = selectExclusiveCaptureFormat(*client.Get(), mix, s.config.inputSampleRate,
                s.config.inputPcm24In32, exclusiveFormat, captureFormat))) return hr;
            captureWave = &exclusiveFormat.Format;
        }
        else if (!decodeWaveFormat(mix,captureFormat, s.config.stereoDownmix ? PcmCodec::DecodePolicy::surroundToStereo : PcmCodec::DecodePolicy::stereoOnly)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        const auto rate = captureFormat.sampleRate;
        if (s.config.highQualitySrc && !highQualityPairAvailable(rate, s.config.outputRate))
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        PcmCodec codec;
        if (!s.config.highQualitySrc)
        {
            const auto requestedPrefill = requiredPrefill(s.config.outputPeriodFrames, rate, s.config.outputRate);
            if (!requestedPrefill) return AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (s.config.targetInputFrames < requestedPrefill) return AUDCLNT_E_BUFFER_SIZE_ERROR;
        }
        const bool idleRecovery = s.config.loopback && s.config.loopbackKeepAlive && !s.config.highQualitySrc
            && !s.config.retainStartupReserve && !s.config.experimentalClockRate;
        const bool trimStartupSilence = !s.config.loopback && !s.config.exclusiveInput && s.config.exclusiveOutput;
        const bool outputSupportsSilentPrefill = s.config.outputRate == 48000
            || (s.config.exclusiveOutput && (s.config.outputRate == 44100
                || s.config.outputRate == 88200 || s.config.outputRate == 96000));
        const bool silentPrefill = rate == 48000 && outputSupportsSilentPrefill
            && !s.config.loopback && !s.config.exclusiveInput
            && s.config.targetInputFrames % transport::frames == 0
            && s.config.outputBackend == OutputBackend::wasapi && !s.config.entryGate
            && !s.config.highQualitySrc && !s.config.retainStartupReserve && !s.config.experimentalClockRate
            && !s.config.timingTraceSeconds && !s.deadlineTiming.enabled;
        if (!s.clock.prepare(rate, s.config.outputRate, 8192, s.config.targetInputFrames, true,
            !s.config.highQualitySrc, s.config.retainStartupReserve, s.config.experimentalClockRate,
            s.config.highQualitySrc, idleRecovery, trimStartupSilence, silentPrefill))
            return s.clock.preparationFailure() == CaptureClockBridge::PreparationFailure::bufferBudget
                ? AUDCLNT_E_BUFFER_SIZE_ERROR : AUDCLNT_E_UNSUPPORTED_FORMAT;
        // The fixed stage's explicit raw budget includes future support and a
        // packet reserve. Its actual converted target must cover this burst.
        // The endpoint's actual (possibly aligned) buffer is checked again later.
        if (s.clock.metadata().fixedSrcActive && !s.clock.supportsOutputBurst(s.config.outputPeriodFrames))
            return AUDCLNT_E_BUFFER_SIZE_ERROR;
        if (!codec.prepare(captureFormat,PcmCodec::Dither::off,1,8192, s.config.stereoDownmix ? PcmCodec::DecodePolicy::surroundToStereo : PcmCodec::DecodePolicy::stereoOnly)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (s.config.loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        if (s.config.exclusiveInput)
        {
            REFERENCE_TIME period = 0;
            if (FAILED(hr = exclusiveCapturePeriod(*client.Get(), rate, s.config.inputPeriodFrames, period))) return hr;
            hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, flags, period, period, captureWave, nullptr);
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
            {
                UINT32 aligned = 0;
                if (FAILED(hr = client->GetBufferSize(&aligned))) return hr;
                if (!aligned || aligned > 8192) return E_BOUNDS;
                period = static_cast<REFERENCE_TIME>(std::llround(1e7 * aligned / rate));
                client.Reset();
                if (FAILED(hr = activate(s.config.captureId, eCapture, client))) return hr;
                // One same-endpoint, same-format alignment retry only.
                hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, flags, period, period, captureWave, nullptr);
            }
        }
        else
        {
            // Retain native PCM independently of startup prefill. Timely capture
            // still drains every available packet; no extra waiting is introduced.
            // The Microsoft CaptureSharedEventDriven sample uses a nonzero shared
            // event buffer duration, despite Initialize's conflicting zero-only
            // remark. Actual returned capacity, not this request, is reported.
            const auto captureStorage = s.clock.metadata();
            const auto legacyDuration = static_cast<REFERENCE_TIME>(transport::nativeCaptureDuration100ns(
                rate, s.config.targetInputFrames, captureStorage.rawCapacityFrames,
                captureStorage.rawFilterLookaheadFrames));
            if (!legacyDuration) return E_BOUNDS;
            const auto captureDuration = idleRecovery ? static_cast<REFERENCE_TIME>(transport::nativeCaptureDuration100ns(
                rate, s.config.targetInputFrames, captureStorage.rawCapacityFrames,
                captureStorage.rawFilterLookaheadFrames, true)) : legacyDuration;
            const auto rejectedDuration = [](HRESULT result)
            { return result == E_INVALIDARG || result == AUDCLNT_E_BUFFER_SIZE_ERROR; };
            const auto reactivateCapture = [&]()
            {
                client.Reset();
                return activate(s.config.captureId, s.config.loopback ? eRender : eCapture, client);
            };
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, captureDuration, 0, mix, nullptr);
            if (captureDuration != legacyDuration && rejectedDuration(hr))
            {
                if (FAILED(hr = reactivateCapture())) return hr;
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, legacyDuration, 0, mix, nullptr);
            }
            if (rejectedDuration(hr))
            {
                if (FAILED(hr = reactivateCapture())) return hr;
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, mix, nullptr);
            }
        }
        if (FAILED(hr)) return hr;
        if (FAILED(hr = client->SetEventHandle(event.handle))) return hr;
        UINT32 size = 0;
        if (FAILED(hr = client->GetBufferSize(&size))) return hr;
        // Shared capacity is not a packet length. Exclusive event buffers must
        // fit the same storage; every actual packet still passes continuity's
        // >8192 rejection before any array access.
        if (!size || (s.config.exclusiveInput && size > 8192)) return E_BOUNDS;
        s.inputRate = rate; s.captureSize = size;
        s.captureTestTone.prepare(rate);
        s.inputChannels = captureFormat.channels; s.inputChannelMask = captureFormat.channelMask;
        s.inputBits = captureFormat.containerBits; s.inputValid = captureFormat.validBits;
        s.inputFloat = captureFormat.type == PcmCodec::Type::float32;
        s.inputExclusive = s.config.exclusiveInput;
        s.inputPeriod = s.config.exclusiveInput ? size : 0;
        s.trace.inputLimit = uint64_t(rate) * s.config.timingTraceSeconds;
        ComPtr<IAudioCaptureClient> capture;
        if (FAILED(hr = client->GetService(IID_PPV_ARGS(&capture)))) return hr;
        transport::WasapiSessionDisconnect sessionDisconnect;
        if (!s.config.exclusiveInput) (void)sessionDisconnect.attachClient(*client.Get(), event.handle);
        ComPtr<IAudioRenderClient> sourceRender;
        UINT32 sourceSize = 0;
        const bool maintainSource = s.config.loopback && s.config.loopbackKeepAlive;
        if (maintainSource)
        {
            auto setupSource = [&]() -> HRESULT
            {
                if (!keepAliveEvent.handle) return HRESULT_FROM_WIN32(GetLastError());
                HRESULT sourceHr = activate(s.config.captureId, eRender, keepAlive);
                if (FAILED(sourceHr)) return sourceHr;
                if (FAILED(sourceHr = keepAlive->Initialize(AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr))) return sourceHr;
                if (FAILED(sourceHr = keepAlive->SetEventHandle(keepAliveEvent.handle))) return sourceHr;
                if (FAILED(sourceHr = keepAlive->GetBufferSize(&sourceSize))) return sourceHr;
                if (!sourceSize || sourceSize > 8192) return E_BOUNDS;
                return keepAlive->GetService(IID_PPV_ARGS(&sourceRender));
            };
            s.keepAliveError = hr = setupSource();
            if (FAILED(hr)) return hr;
            s.keepAliveSize = sourceSize;
        }
        std::array<std::array<float, 8192>, 2> planar{};
        const float* channels[2]{planar[0].data(), planar[1].data()};
        float* mutableChannels[2]{planar[0].data(), planar[1].data()};
        std::array<std::array<float, 8192>, 2> gap{};
        float* gapChannels[2]{gap[0].data(), gap[1].data()};
        const float* gapInput[2]{gap[0].data(), gap[1].data()};
        transport::CaptureContinuity continuity;
        bool firstCapturePacket = true;
        // A known loss may use at most one explicitly selected prefill of
        // replacement frames, also bounded by the fixed capture arrays.
        if (!continuity.reset(rate, std::min(s.config.targetInputFrames, 8192u))) return E_INVALIDARG;
        transport::CaptureGapConcealment concealment;
        transport::AudioThreadPriority priority;
        if (!priority.registered()) return HRESULT_FROM_WIN32(priority.registrationError());
        // Prefer timely ingress within Pro Audio without promoting the process
        // or changing the render/DSP thread policy. MMCSS remains best effort.
        if (!priority.requestRelativePriority(AVRT_PRIORITY_HIGH))
            return HRESULT_FROM_WIN32(priority.relativePriorityError());
        transport::CaptureServiceWait serviceWait(s.config.loopback);
        s.captureServiceTimerFailure = serviceWait.failure();
        StopOnExit stopCaptureClient{client.Get()}, stopSource{keepAlive.Get()};
        // Publish the source format/bridge, not a running producer. A slow DAC
        // initialization must not fill the source FIFO before it can consume.
        s.silentPrefillEnabled.store(silentPrefill, std::memory_order_release);
        s.capturePrepared.store(true, std::memory_order_release); SetEvent(s.setupEvent.handle);
        // Preserve the post-worker render-start budget for exclusive and RAW
        // even when the capture client has already finished preparing.
        if (s.pendingStartupWorker && (s.config.exclusiveOutput || s.config.rawOutput)
            && FAILED(hr = waitForStartupPeer(s.stopEvent.handle, s.workerPreparedEvent.handle, s.workerPrepared)))
            return hr == E_ABORT && s.stopping.load() ? S_OK : hr;
        if (FAILED(hr = waitForStartupPeer(s.stopEvent.handle, s.renderStartedEvent.handle, s.renderStarted)))
            return hr == E_ABORT && s.stopping.load() ? S_OK : hr;
        // A requested stop before capture Start is an orderly unused stream,
        // not a producer fault. Render retains its own setup failure, if any.
        if (s.stopping.load() || s.stopCapture.load()) return S_OK;
        if (FAILED(hr = client->Start())) return hr;
        stopCaptureClient.started = true;
        s.captureStarted = true;
        if (maintainSource)
        {
            const auto started = primeAndStartSharedSilence(*keepAlive.Get(), *sourceRender.Get(), sourceSize);
            s.keepAliveSubmitted = started.frames;
            s.keepAliveError = hr = started.error;
            if (FAILED(hr)) return hr;
            stopSource.started = true; s.keepAliveRunning = true;
            s.keepAliveStarted = true;
        }
        s.capturePhase = Phase::active;
        HANDLE events[3]{s.stopEvent.handle, event.handle, keepAliveEvent.handle};
        const DWORD eventCount = maintainSource ? 3 : 2;
        CaptureProgressDeadline progress(GetTickCount64());
        using Service = CaptureProgressDeadline::Service;
        const auto service = s.config.exclusiveInput ? Service::eventOnly
            : s.config.loopback ? Service::loopback
            : s.config.outputBackend == OutputBackend::wasapi ? Service::sharedInput : Service::eventOnly;
        auto feedSource = [&]() -> HRESULT
        {
            if (!maintainSource) return S_OK;
            auto* calls = s.captureTiming.enabled ? &s.captureSourceCalls : nullptr;
            const auto begin = s.deadlineTick();
            const auto submitted = submitSharedSilence(*keepAlive.Get(), *sourceRender.Get(), sourceSize, calls);
            if (calls)
            {
                transport::CaptureTimingTail::Record record;
                record.stage = transport::CaptureTimingTail::Stage::sourceFeed;
                record.begin = begin; record.end = s.deadlineTick(); record.frames = submitted.frames;
                record.result = submitted.error; record.sourceCalls = *calls;
                s.appendCaptureTiming(record);
            }
            s.keepAliveError = submitted.error;
            s.keepAliveSubmitted.fetch_add(submitted.frames, std::memory_order_relaxed);
            return submitted.error;
        };
        using CaptureStage = transport::CaptureTimingTail::Stage;
        auto nextPacket = [&](UINT32& available) noexcept
        {
            const auto begin = s.deadlineTick();
            const auto result = capture->GetNextPacketSize(&available);
            if (s.captureTiming.enabled) s.appendCaptureTiming({CaptureStage::nextPacket, begin, s.deadlineTick(), 0, 0, available, 0, result});
            return result;
        };
        while (!s.stopping.load() && !s.stopCapture.load())
        {
            const auto waitBegin = s.deadlineTick();
            auto* calls = s.captureTiming.enabled ? &s.captureWaitCalls : nullptr;
            const auto waited = serviceWait.wait(eventCount, events,
                progress.waitMilliseconds(GetTickCount64(), service), calls);
            const auto wait = waited.status;
            const auto waitError = waited.error;
            s.captureServiceTimerFailure = serviceWait.failure();
            if (calls)
            {
                transport::CaptureTimingTail::Record record;
                record.stage = CaptureStage::wait; record.begin = waitBegin; record.end = s.deadlineTick();
                record.result = static_cast<int32_t>(wait); record.serviceTimerArmed = waited.timerArmed;
                record.waitCalls = *calls; s.appendCaptureTiming(record);
            }
            if (s.stopCapture.load()) break;
            if (wait == WAIT_OBJECT_0) break;
            if (s.stopping.load()) break;
            if (FAILED(hr = sessionDisconnect.error())) { recordFault(CaptureFaultStage::wait, hr); break; }
            if (wait == WAIT_FAILED) { hr = HRESULT_FROM_WIN32(waitError); recordFault(CaptureFaultStage::wait, hr); break; }
            // Source events alone do NOT prove loopback is progressing. This
            // also bounds startup priming if SILENT never yields capture data.
            if (progress.timedOut(GetTickCount64(), service, wait))
            { ++s.captureProgressTimeouts; hr = transport::classifyWasapiWaitTimeout(*client.Get()); recordFault(CaptureFaultStage::progressTimeout, hr); break; }
            if (!waited.serviceTimer && wait != WAIT_TIMEOUT && (wait < WAIT_OBJECT_0 + 1 || wait >= WAIT_OBJECT_0 + eventCount))
            { hr = E_UNEXPECTED; recordFault(CaptureFaultStage::wait, hr); break; }
            // Service on an event, private timer or loopback poll timeout. Neither a
            // wake nor a successful silence feed renews real capture progress.
            if (FAILED(hr = feedSource())) { recordFault(CaptureFaultStage::sourceFeed, hr); break; }
            // GetNextPacketSize is shared-only. An exclusive buffer event
            // authorizes one GetBuffer attempt; its returned count is the
            // complete packet length, never a guessed shared queue size.
            UINT32 available = 1;
            const bool timedPoll = service == Service::sharedInput && wait == WAIT_TIMEOUT;
            if (!s.config.exclusiveInput)
            {
                available = 0;
                if (FAILED(hr = nextPacket(available))) { recordFault(CaptureFaultStage::getNextPacketSize, hr); break; }
                if (timedPoll)
                {
                    s.sharedCaptureTimedPolls.fetch_add(1, std::memory_order_relaxed);
                    if (!available) s.sharedCaptureEmptyTimedPolls.fetch_add(1, std::memory_order_relaxed);
                }
                if (!available) ++s.emptyCapturePolls;
            }
            while (available && !s.stopping.load() && !s.stopCapture.load())
            {
                BYTE* bytes = nullptr; UINT32 count = 0; DWORD flagsRead = 0;
                UINT64 position = 0, qpc = 0;
                StartupOccupancy::CaptureScope startupCapture(s.startupOccupancy);
                const auto getBegin = s.deadlineTick();
                startupCapture.beginGet();
                hr = capture->GetBuffer(&bytes, &count, &flagsRead, &position, &qpc);
                startupCapture.endGet(hr, position, qpc, count, flagsRead);
                const auto getEnd = s.deadlineTick();
                if (s.captureTiming.enabled) s.appendCaptureTiming({CaptureStage::getBuffer, getBegin, getEnd, position, qpc, count, flagsRead, hr});
                if (s.config.exclusiveInput && hr == AUDCLNT_E_BUFFER_ERROR)
                {
                    // No packet was acquired. Microsoft requires waiting for
                    // the next processing pass; this cannot publish PCM or
                    // renew the accepted-packet progress deadline.
                    ++s.emptyCapturePolls;
                    hr = S_OK;
                    break;
                }
                if (FAILED(hr))
                { s.clock.invalidateCaptureClock(); recordFault(CaptureFaultStage::getBuffer, hr); break; }
                // BUFFER_EMPTY leaves bytes/timestamps undefined and owns no
                // nonzero packet. It must not alter continuity or push data.
                if (!count) { ++s.emptyCapturePolls; break; }
                if (flagsRead & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) ++s.timestampErrors;
                const bool discontinuity = (flagsRead & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
                if (discontinuity)
                {
                    if (s.renderStarted.load(std::memory_order_acquire)) ++s.discontinuitiesAfterRenderStart;
                    else ++s.discontinuitiesBeforeRenderStart;
                }
                if (firstCapturePacket)
                {
                    s.firstCapturePacketDiscontinuity.store(int(discontinuity), std::memory_order_release);
                    firstCapturePacket = false;
                }
                const bool timestampValid = !(flagsRead & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR);
                const auto decision = continuity.inspect(position, count, discontinuity, timestampValid, rate);
                if (startupCapture.recording) startupCapture.record.gapFrames = decision.missingFrames;
                const bool cleanClockPacket = timestampValid && !decision.recovery
                    && !decision.missingFrames && !(flagsRead & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY);
                // Reset before rejected / repaired chronology can publish. The
                // estimator cannot overrule CaptureContinuity's PCM decision.
                if (!cleanClockPacket || !decision.accepted) s.clock.invalidateCaptureClock();
                const bool valid = decision.accepted
                    && (bytes || (flagsRead & AUDCLNT_BUFFERFLAGS_SILENT));
                CaptureFault packet;
                packet.hasPacket = true; packet.position = position; packet.packetFrames = count;
                packet.packetFlags = flagsRead; packet.inputRate = rate; packet.rejectReason = decision.rejectReason;
                packet.anchored = continuity.hasAnchor(); packet.expectedPosition = continuity.expectedPosition();
                if (timestampValid && packet.anchored && position >= packet.expectedPosition)
                { packet.forwardGapKnown = true; packet.forwardGapFrames = position - packet.expectedPosition; }
                auto packetFault = [&](CaptureFaultStage stage, HRESULT error) noexcept { s.clock.invalidateCaptureClock(); recordFault(stage, error, packet); };
                if (valid)
                {
                    const auto decodeBegin = s.deadlineTick();
                    if (flagsRead & AUDCLNT_BUFFERFLAGS_SILENT)
                        for (auto& channel : planar) std::fill_n(channel.data(),count,0.0f);
                    else if (!codec.decode({reinterpret_cast<const std::byte*>(bytes),size_t(count)*captureFormat.blockAlign},
                        {planar[0].data(),count},{planar[1].data(),count}))
                    { ++s.conversionFailures; hr=E_FAIL; packetFault(CaptureFaultStage::decode, hr); }
                    if (s.captureTiming.enabled) s.appendCaptureTiming({CaptureStage::decode, decodeBegin, s.deadlineTick(), position, qpc, count, flagsRead, hr});
                }
                const auto releaseBegin = s.deadlineTick();
                const auto release = capture->ReleaseBuffer(count);
                if (startupCapture.recording) startupCapture.record.releaseResult = release;
                if (s.captureTiming.enabled) s.appendCaptureTiming({CaptureStage::releaseBuffer, releaseBegin, s.deadlineTick(), position, qpc, count, flagsRead, release});
                if (FAILED(release)) { hr = release; packetFault(CaptureFaultStage::releaseBuffer, hr); break; }
                if (FAILED(hr)) break;
                if (s.stopCapture.load()) break;
                if (!valid)
                { hr = E_FAIL; packetFault(decision.accepted ? CaptureFaultStage::missingPayload : CaptureFaultStage::continuityRejected, hr); break; }
                const auto publishBegin = s.deadlineTick();
                bool packetPublished = false;
                auto publishEnd = [&](HRESULT result) noexcept
                {
                    const auto end = s.deadlineTick();
                    if (s.captureTiming.enabled) s.appendCaptureTiming({CaptureStage::publish, publishBegin, end, position, qpc, count, flagsRead, result});
                    if (s.serviceHistory.recording())
                    {
                        transport::CapturePublicationService record;
                        record.getBeginQpc = getBegin; record.getEndQpc = getEnd;
                        record.publishBeginQpc = publishBegin; record.publishEndQpc = end;
                        record.devicePosition = position; record.deviceQpc100ns = qpc; record.timestampValid = timestampValid;
                        record.frames = count; record.flags = flagsRead; record.requestedConcealmentFrames = decision.missingFrames;
                        record.result = result; record.fifoAccepted = packetPublished;
                        record.publishedClockFramesAfter = s.clock.publishedInputFrames();
                        s.serviceHistory.appendCapture(record);
                        if (!packetPublished) s.serviceHistory.reject(s.clock.capacityRejection(), publishBegin, end);
                    }
                };
                bool repeatedWaveform = false;
                const bool bridgedGap = decision.missingFrames
                    && concealment.renderGap(gapChannels, decision.missingFrames, rate, channels, count, &repeatedWaveform);
                // Capture stereo after decode/selected channel conversion, before
                // concealment. This is not native multichannel PCM.
                s.trace.capture(channels, count, position, qpc, flagsRead);
                if (s.capturePcm) s.capturePcm->stage(channels, count);
                double energy = 0;
                uint64_t signalFrames = 0, peakFrames = 0;
                for (UINT32 i = 0; i < count; ++i)
                {
                    const double left = planar[0][i], right = planar[1][i];
                    energy += left * left + right * right;
                    const auto peak = std::max(std::abs(left), std::abs(right));
                    signalFrames += peak > 1.0e-7;
                    peakFrames += peak > transport::inputTestTonePeakCap;
                }
                s.captureSignalEnergy.store(s.captureSignalEnergy.load(std::memory_order_relaxed) + energy, std::memory_order_relaxed);
                s.captureSignalFrames.fetch_add(signalFrames, std::memory_order_relaxed);
                if ((flagsRead & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) || decision.missingFrames)
                    s.captureTestTone.reset();
                s.observeTestInput(channels, count, energy, signalFrames != 0, peakFrames);
                concealment.processPacket(mutableChannels, count, decision.recovery && !bridgedGap,
                    timestampValid && packet.anchored && position == packet.expectedPosition);
                if (decision.missingFrames)
                {
                    startupCapture.beginPush(s.clock, decision.missingFrames);
                    const auto repair = s.clock.pushCaptureRepair(gapInput, decision.missingFrames, channels, count);
                    startupCapture.endPush(s.clock, repair == ClockBridge::CaptureRepairResult::accepted,
                        repair == ClockBridge::CaptureRepairResult::accepted ? S_OK
                        : repair == ClockBridge::CaptureRepairResult::bufferBudget ? E_BOUNDS : E_FAIL);
                    if (repair != ClockBridge::CaptureRepairResult::accepted)
                    {
                        const bool budget = repair == ClockBridge::CaptureRepairResult::bufferBudget;
                        hr = budget ? E_BOUNDS : E_FAIL;
                        publishEnd(hr);
                        packetFault(budget ? CaptureFaultStage::recoveryBudget : CaptureFaultStage::gapFifoPush, hr);
                        break;
                    }
                    s.captureConcealedFrames.fetch_add(decision.missingFrames, std::memory_order_relaxed);
                    if (repeatedWaveform)
                        s.captureWaveformConcealedFrames.fetch_add(decision.missingFrames, std::memory_order_relaxed);
                    packetPublished = true;
                }
                else
                {
                    startupCapture.beginPush(s.clock, 0);
                    const bool pushed = s.clock.pushCapturePacket(channels, count,
                        timestampValid && !decision.recovery && !(flagsRead & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY));
                    startupCapture.endPush(s.clock, pushed, pushed ? S_OK : E_FAIL);
                    if (!pushed)
                    { hr = E_FAIL; publishEnd(hr); packetFault(CaptureFaultStage::packetFifoPush, hr); break; }
                    packetPublished = true;
                }
                if (!continuity.commit(position, count, timestampValid)) { hr = E_FAIL; publishEnd(hr); packetFault(CaptureFaultStage::continuityCommit, hr); break; }
                if (cleanClockPacket) s.clock.observeCaptureClock(position, qpc);
                if (decision.recovery) s.captureRecoveries.fetch_add(1, std::memory_order_relaxed);
                progress.accepted(GetTickCount64(), count);
                if (timedPoll) s.sharedCaptureTimedFrames.fetch_add(count, std::memory_order_relaxed);
                publishEnd(S_OK);
                if (decision.recovery)
                    s.captureTiming.markRecovery(packet.expectedPosition, position, decision.missingFrames,
                        count, flagsRead, packet.anchored, timestampValid);
                if (s.capturePcm)
                    s.capturePcm->commit(channels, count, decision.recovery, packet.expectedPosition, packet.anchored,
                        {position, qpc, count, flagsRead, decision.missingFrames, 0, 0, timestampValid}, gapInput);
                // A continuously nonempty capture queue must not starve the
                // source client by keeping us inside this drain loop forever.
                if (s.config.exclusiveInput) available = 0;
                else
                {
                    if (FAILED(hr = feedSource())) { recordFault(CaptureFaultStage::sourceFeed, hr); break; }
                    if (FAILED(hr = nextPacket(available))) { recordFault(CaptureFaultStage::getNextPacketSize, hr); break; }
                }
            }
            if (FAILED(hr)) break;
        }
        return hr;
    };
    const HRESULT hr = body();
    if (FAILED(hr) && s.captureTiming.enabled) s.captureTiming.frozen = true;
    if (FAILED(hr)) recordFault(CaptureFaultStage::setup, hr); // Initialisation fallback; never overwrites the first runtime stage.
    s.keepAliveRunning = false;
    s.captureError.store(hr); SetEvent(s.setupEvent.handle);
    s.capturePhase = FAILED(hr) ? Phase::failed : Phase::stopped;
    // Once render has started, render owns the fault drain. A producer fault
    // must not stop hardware before the consumer's queued ramp can play.
    if (FAILED(hr) && !s.renderStarted.load()) { s.stopping = true; SetEvent(s.stopEvent.handle); }
}
void WasapiBackend::renderMain()
{
    auto& s = *state;
    if (s.config.asioCaptureInput) { renderAsioMain(); return; }
    const auto startupResult = [&](HRESULT result) noexcept
    {
        // A requested shutdown before any render Start is an unused client.
        // Preserve actual setup/wait errors and every abort after Start.
        return result == E_ABORT && s.stopping.load(std::memory_order_acquire)
            && !s.renderStarted.load(std::memory_order_acquire) ? S_OK : result;
    };
    const auto setupStarted = GetTickCount64();
    const auto waitForCapture = [&]
    {
        const auto elapsed = GetTickCount64() - setupStarted;
        const auto remaining = elapsed < 10000 ? static_cast<DWORD>(10000 - elapsed) : DWORD{0};
        return waitForStartupPeer(s.stopEvent.handle, s.setupEvent.handle, s.capturePrepared, remaining);
    };
    // A shared output can initialize a stopped client while the distinct
    // ingress opens. RAW uses this path with shared capture.
    const bool parallelSetup = s.config.outputBackend == OutputBackend::wasapi
        && !s.config.exclusiveOutput && !s.config.entryGate && (!s.config.rawOutput || !s.config.exclusiveInput)
        && _wcsicmp(s.config.captureId.c_str(), s.config.renderId.c_str()) != 0;
    auto setupResult = parallelSetup ? S_OK : waitForCapture();
    const bool waitBeforeExclusiveOpen = s.pendingStartupWorker && s.config.exclusiveOutput;
    if (SUCCEEDED(setupResult) && waitBeforeExclusiveOpen)
        setupResult = waitForStartupPeer(s.stopEvent.handle, s.workerPreparedEvent.handle, s.workerPrepared);
    if (FAILED(setupResult))
    {
        const auto result = startupResult(setupResult);
        s.renderError = result;
        s.renderPhase = FAILED(result) ? Phase::failed : Phase::stopped;
        s.stopping = true; SetEvent(s.stopEvent.handle); return;
    }
    if (s.config.outputBackend == OutputBackend::asio) { renderAsioMain(); return; }
    Apartment apartment;
    WasapiRenderStream original;
    std::optional<WasapiRenderStream> alternate;
    auto* active = &original;
    WasapiRenderStream* standby = nullptr;
    auto body = [&]() -> HRESULT
    {
        WAVEFORMATEXTENSIBLE format{};
        PcmCodec::Format outputFormat;
        PcmCodec codec;
        bool dither = false;
        auto& client = original.client;
        auto& size = original.capacity;
        original.raw = s.config.rawOutput;
        const auto publishFormat = [&]
        {
            s.outputBits = outputFormat.containerBits; s.outputValid = outputFormat.validBits;
            s.outputFloat = outputFormat.type == PcmCodec::Type::float32; s.outputDither = dither;
            s.outputLineage.setFormat(outputFormat, dither);
        };
        const auto prepareClient = [&]() -> HRESULT
        {
            if (FAILED(apartment.hr)) return apartment.hr;
            if (!original.event.handle) return HRESULT_FROM_WIN32(GetLastError());
            if (s.stopping.load(std::memory_order_acquire) || s.stopCapture.load(std::memory_order_acquire)) return E_ABORT;
            HRESULT hr = activate(s.config.renderId, eRender, client);
            if (FAILED(hr)) return hr;
            if (FAILED(hr = configureRawOutput(*client.Get(), s.config.exclusiveOutput, s.config.rawOutput))) return hr;
            const auto mode = s.config.exclusiveOutput ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED;
            hr = selectOutputWaveFormat(s.config.outputRate, s.config.outputFormat, s.config.exclusiveOutput,
                format, outputFormat, [&](const WAVEFORMATEX* wave)
            {
                WAVEFORMATEX* closest=nullptr;
                const auto supported = client->IsFormatSupported(mode,wave,mode==AUDCLNT_SHAREMODE_SHARED ? &closest : nullptr);
                CoTaskMemFree(closest);
                return supported;
            });
            if (FAILED(hr)) return hr;
            dither = s.config.integerDither && outputFormat.type == PcmCodec::Type::signedInteger;
            if (!codec.prepare(outputFormat, dither ? PcmCodec::Dither::tpdf : PcmCodec::Dither::off, 1, 8192)) return E_INVALIDARG;
            if (!parallelSetup) publishFormat();
            if (s.stopping.load(std::memory_order_acquire) || s.stopCapture.load(std::memory_order_acquire)) return E_ABORT;
            if (s.config.entryGate)
            {
                // The exact format, codec and capture resources are prepared;
                // Exclusive access still awaits verified system-output ownership.
                // Capture and the loopback keepalive also wait for render Start.
                s.renderArmed.store(true, std::memory_order_release);
                hr = waitForEntryGate(s.stopEvent.handle, s.config.entryGate);
                s.renderArmed.store(false, std::memory_order_release);
                if (FAILED(hr)) return hr;
            }
            if (s.stopping.load(std::memory_order_acquire) || s.stopCapture.load(std::memory_order_acquire)) return E_ABORT;
            if (s.config.exclusiveOutput)
            {
                auto period = static_cast<REFERENCE_TIME>(std::llround(1e7 * s.config.outputPeriodFrames / s.config.outputRate));
                hr = client->Initialize(mode, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &format.Format, nullptr);
                if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
                {
                    UINT32 aligned = 0;
                    if (FAILED(hr = client->GetBufferSize(&aligned))) return hr;
                    period = static_cast<REFERENCE_TIME>(std::llround(1e7 * aligned / s.config.outputRate));
                    client.Reset();
                    if (FAILED(hr = activate(s.config.renderId, eRender, client))) return hr;
                    if (s.stopping.load(std::memory_order_acquire) || s.stopCapture.load(std::memory_order_acquire)) return E_ABORT;
                    hr = client->Initialize(mode, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &format.Format, nullptr);
                }
            }
            else
                hr = initializeSharedRender(*client.Get(), format.Format, s.config.outputPeriodFrames);
            if (FAILED(hr)) return hr;
            if (FAILED(hr = client->SetEventHandle(original.event.handle))) return hr;
            if (FAILED(hr = client->GetBufferSize(&size))) return hr;
            original.buffer = planWasapiRenderBuffer(s.config.exclusiveOutput, s.config.outputPeriodFrames, size);
            if (!original.buffer.burst) return E_BOUNDS;
            return S_OK;
        };
        const auto prepared = prepareClient();
        // A failed capture still takes precedence over a speculative output
        // setup error. Read the published source clock only after this wait.
        if (parallelSetup)
        {
            const auto captureResult = waitForCapture();
            if (FAILED(captureResult)) return captureResult;
            if (s.stopping.load(std::memory_order_acquire) || s.stopCapture.load(std::memory_order_acquire)) return E_ABORT;
        }
        if (FAILED(prepared)) return prepared;
        if (parallelSetup) publishFormat();
        // Keep the negotiated capacity available even when the route cannot start.
        s.renderSize = size;
        HRESULT hr = S_OK;
        if (s.pendingStartupWorker && !waitBeforeExclusiveOpen)
        {
            // Both clients may be initialized while DSP prepares. No output
            // buffer is submitted, and capture still waits for render Start.
            hr = waitForStartupPeer(s.stopEvent.handle, s.workerPreparedEvent.handle, s.workerPrepared);
            if (FAILED(hr)) return hr;
            if (s.stopping.load(std::memory_order_acquire) || s.stopCapture.load(std::memory_order_acquire)) return E_ABORT;
        }
        // A worker need not be scheduled inside a device callback. Reserve at
        // least its largest burst; do not treat callback subdivisions as time.
        const auto admitsBurst = [&](UINT32 frames) noexcept
        {
            return frames && frames <= 8192 && s.pipeline.acceptsBurst(frames)
                && (s.clock.metadata().fixedSrcActive ? s.clock.supportsOutputBurst(frames)
                    : s.config.targetInputFrames >= requiredPrefill(frames, s.inputRate.load(), s.config.outputRate));
        };
        if (!admitsBurst(original.buffer.burst)) return AUDCLNT_E_BUFFER_SIZE_ERROR;
        s.actualPeriod = s.config.exclusiveOutput ? size : s.config.outputPeriodFrames;
        s.outputClientRate = s.config.outputRate;
        const auto publishClient = [&]
        {
            s.renderSize.store(active->capacity, std::memory_order_relaxed);
            s.startupOutputEffects.store(active->effects, std::memory_order_release);
            s.outputDuckingError.store(active->ducking.error, std::memory_order_relaxed);
            s.outputDuckingState.store(active->ducking.state, std::memory_order_release);
            s.wasapiOutputStreamLatency100ns.store(active->streamLatency100ns, std::memory_order_relaxed);
            s.activeRawOutput.store(active->raw, std::memory_order_release);
        };
        hr = original.acquireServices(s.config.exclusiveOutput, &s.trace.frequencyResult);
        s.trace.frequency = original.frequency;
        publishClient();
        if (FAILED(hr)) return hr;
        const auto prepareStandby = [&](WasapiRenderStream& candidate)
        {
            if (!candidate.event.handle) return false;
            candidate.raw = !original.raw;
            if (FAILED(activate(s.config.renderId, eRender, candidate.client))
                || FAILED(configureRawOutput(*candidate.client.Get(), false, candidate.raw))) return false;
            WAVEFORMATEX* closest = nullptr;
            const auto support = candidate.client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, &format.Format, &closest);
            CoTaskMemFree(closest);
            if (support != S_OK
                || FAILED(initializeSharedRender(*candidate.client.Get(), format.Format, s.config.outputPeriodFrames))
                || FAILED(candidate.client->SetEventHandle(candidate.event.handle))
                || FAILED(candidate.client->GetBufferSize(&candidate.capacity))) return false;
            candidate.buffer = planWasapiRenderBuffer(false, s.config.outputPeriodFrames, candidate.capacity);
            return admitsBurst(candidate.buffer.burst) && SUCCEEDED(candidate.acquireServices(false));
        };
        // Fixed-format handover keeps the original capture and PCM cursor. Keep
        // single-stream timing evidence and experimental clocks on their existing paths.
        if (parallelSetup && !s.config.exclusiveInput && !s.config.highQualitySrc
            && !s.config.experimentalClockRate && !s.config.retainStartupReserve
            && !s.config.timingTraceSeconds && !s.deadlineTiming.enabled
            && !s.stopping.load() && !s.stopCapture.load())
        {
            if (prepareStandby(alternate.emplace())) standby = &*alternate;
            else alternate.reset();
        }
        State::RenderCursor renderCursor;
        transport::RenderTestToneDetector renderTestTone;
        renderTestTone.prepare(outputFormat);
        std::array<std::array<float,8192>,2> encodedSource{};
        std::array<std::byte, 8192 * 8> exclusiveStaging;
        BYTE* initial = nullptr;
        const auto prime = original.buffer.queue;
        if (FAILED(hr = original.render->GetBuffer(prime, &initial))) return hr;
        const bool initialLineage = s.outputLineage.begin(prime, true);
        if (initialLineage) s.outputLineage.stageEncoded({}, false, AUDCLNT_BUFFERFLAGS_SILENT);
        const auto initialBegin = initialLineage ? StartupOccupancy::tick() : 0;
        hr = original.render->ReleaseBuffer(prime, AUDCLNT_BUFFERFLAGS_SILENT);
        const auto initialEnd = initialLineage ? StartupOccupancy::tick() : 0;
        s.outputLineage.commit(hr, initialBegin, initialEnd);
        if (FAILED(hr)) return hr;
        s.trace.render(nullptr, prime, 2);
        transport::AudioThreadPriority priority;
        if (!priority.registered()) return HRESULT_FROM_WIN32(priority.registrationError());
        if (s.stopping.load() || s.stopCapture.load()) return E_ABORT;
        const bool defaultDriverClock = !s.config.experimentalClockRate && !s.config.retainStartupReserve;
        const bool useRenderClockForBridge = defaultDriverClock || s.config.experimentalClockRate;
        const auto observeClock = [&](uint32_t kind, transport::RenderClockTiming* timing = nullptr) noexcept {
            if (!useRenderClockForBridge && !timing)
            { s.trace.observe(*active->clock.Get(), kind, s.config.outputRate); return; }
            UINT64 position = 0, qpc = 0;
            const auto result = active->clock->GetPosition(&position, &qpc);
            if (timing) *timing = {true, position, active->frequency, qpc, int32_t(result)};
            if (useRenderClockForBridge)
                s.clock.observeRenderClock(position, active->frequency, qpc, result == S_OK);
            s.trace.observation(position, qpc, result, kind, s.config.outputRate);
        };
        observeClock(0);
        if (FAILED(hr = client->Start())) return hr;
        original.started = true;
        observeClock(1);
        s.renderStarted.store(true, std::memory_order_release); s.renderPhase = Phase::active;
        SetEvent(s.renderStartedEvent.handle);
        if (standby)
        {
            s.sharedModeBufferFrames.store(standby->capacity, std::memory_order_relaxed);
            s.sharedModeSlot.store(State::SharedModeSlot::ready, std::memory_order_release);
        }
        bool draining = false;
        HRESULT drainReason = S_OK;
        UINT64 drainPosition = 0;
        ULONGLONG drainStart = 0;
        enum class Handover { idle, proving, drainingOld };
        auto handover = Handover::idle;
        ULONGLONG handoverDeadline = 0;
        const auto handoverTimeout = [&]() noexcept
        {
            const auto rate = s.config.outputRate;
            const auto frames = std::max(active->capacity, standby->capacity);
            return std::clamp<ULONGLONG>((4000ull * frames + rate - 1) / rate, 60, 250);
        };
        const auto rejectHandover = [&](HRESULT reason) noexcept
        {
            standby->retire();
            standby = nullptr;
            handover = Handover::idle;
            s.finishSharedMode(reason, 0);
        };
        while (!s.stopping.load())
        {
            const bool collectTiming = s.deadlineTiming.enabled && !s.deadlineTiming.frozen;
            const bool collectService = !draining && s.serviceHistory.recording();
            const auto waitBeginQpc = (collectTiming || collectService) ? s.deadlineTick() : 0;
            auto* service = collectService ? s.serviceHistory.beginRender(waitBeginQpc) : nullptr;
            // This render owner finalizes every in-flight record, including
            // stop/failure/continue exits. Evidence only; no audio decision.
            struct FinishServiceRecord
            {
                State& state; transport::NativeRenderService* record;
                ~FinishServiceRecord() noexcept
                {
                    if (record) state.serviceHistory.finishRender(*record,
                        state.config.exclusiveOutput ? state.actualPeriod.load() : 0,
                        state.config.outputRate, state.deadlineTiming.frequency);
                }
            } finishService{s, service};
            DWORD timeout = 2000;
            if (handover != Handover::idle)
            {
                const auto now = GetTickCount64();
                timeout = now < handoverDeadline ? static_cast<DWORD>(handoverDeadline - now) : 0;
            }
            const bool watchBoth = handover == Handover::drainingOld;
            const HANDLE events[]{s.stopEvent.handle, active->event.handle, watchBoth ? standby->event.handle : nullptr};
            const auto wait = WaitForMultipleObjects(watchBoth ? 3 : 2, events, FALSE, timeout);
            const auto wakeQpc = (collectTiming || collectService) ? s.deadlineTick() : 0;
            if (service) { service->waitCompleted = true; service->wakeQpc = wakeQpc; service->waitResult = wait; }
            if (wait == WAIT_OBJECT_0) break;
            if (s.stopping.load()) break;
            if (FAILED(hr = active->sessionError())) break;
            if (wait == WAIT_TIMEOUT && handover != Handover::idle)
            {
                rejectHandover(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
                continue;
            }
            const bool activeWake = wait == WAIT_OBJECT_0 + 1;
            if (!activeWake && !(watchBoth && wait == WAIT_OBJECT_0 + 2))
            { hr = wait == WAIT_TIMEOUT ? transport::classifyWasapiWaitTimeout(*active->client.Get()) : HRESULT_FROM_WIN32(GetLastError()); break; }
            transport::RenderClockTiming callbackClock;
            if (!draining)
            {
                observeClock(2, (collectTiming || service) ? &callbackClock : nullptr);
                if (service) service->clock = callbackClock;
            }
            if (draining)
            {
                if (FAILED(s.externalFault.load())) drainReason = s.externalFault.load();
                else if (FAILED(s.captureError.load())) drainReason = s.captureError.load();
                if (FAILED(drainReason)) { int32_t expected = 0; s.renderError.compare_exchange_strong(expected, drainReason); }
                UINT64 position = 0, qpc = 0;
                hr = active->clock->GetPosition(&position, (s.trace.active || useRenderClockForBridge || collectTiming) ? &qpc : nullptr);
                if (collectTiming) callbackClock = {true, position, active->frequency, qpc, int32_t(hr)};
                s.clock.observeRenderClock(position, active->frequency, qpc, hr == S_OK);
                s.trace.drainObservation(position, qpc, hr);
                if (FAILED(hr)) break;
                if (position >= drainPosition) { s.drainCompleted = true; hr = drainReason; break; }
                if (GetTickCount64()-drainStart > 2000) { hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
            }
            UINT32 count = active->buffer.burst;
            UINT32 padding = 0;
            if (!s.config.exclusiveOutput)
            {
                if (FAILED(hr = active->client->GetCurrentPadding(&padding))) break;
                if (padding > active->capacity) { hr = E_FAIL; break; }
                count = active->buffer.writable(padding);
            }
            bool adopted = false;
            BYTE* bytes = nullptr;
            if (standby && s.sharedModeSlot.load(std::memory_order_acquire) == State::SharedModeSlot::pending)
            {
                auto candidateResult = standby->sessionError();
                if (!s.acceptsSharedModeRequest()) candidateResult = E_ABORT;
                else if (handover != Handover::idle && GetTickCount64() >= handoverDeadline)
                    candidateResult = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                if (FAILED(candidateResult)) rejectHandover(candidateResult);
                else if (handover == Handover::idle)
                {
                    // Validate a running candidate while the current stream still
                    // receives programme. Neither proof buffer touches the PCM cursor.
                    ResetEvent(standby->event.handle);
                    candidateResult = standby->submitSilence(standby->buffer.queue);
                    if (SUCCEEDED(candidateResult)) candidateResult = standby->client->Start();
                    if (FAILED(candidateResult)) rejectHandover(candidateResult);
                    else
                    {
                        standby->started = true;
                        handover = Handover::proving;
                        handoverDeadline = GetTickCount64() + handoverTimeout();
                    }
                }
                else if (handover == Handover::proving)
                {
                    UINT32 queued = 0;
                    UINT64 position = 0;
                    candidateResult = standby->client->GetCurrentPadding(&queued);
                    if (SUCCEEDED(candidateResult) && queued > standby->capacity) candidateResult = E_FAIL;
                    if (SUCCEEDED(candidateResult) && queued < standby->buffer.queue)
                    {
                        candidateResult = standby->clock->GetPosition(&position, nullptr);
                        if (candidateResult == S_OK && position)
                        {
                            candidateResult = standby->submitSilence(1);
                            if (SUCCEEDED(candidateResult))
                            {
                                handover = Handover::drainingOld;
                                handoverDeadline = GetTickCount64() + handoverTimeout();
                            }
                        }
                    }
                    if (FAILED(candidateResult)) rejectHandover(candidateResult);
                }
                if (handover == Handover::drainingOld)
                {
                    // The old shared client remains started while its queued
                    // PCM is consumed by the engine. Leave its producer cursor
                    // parked until the old programme and target silence queues empty.
                    UINT32 queued = 0;
                    candidateResult = standby->client->GetCurrentPadding(&queued);
                    if (SUCCEEDED(candidateResult) && queued > standby->capacity) candidateResult = E_FAIL;
                    if (SUCCEEDED(candidateResult) && !padding && !queued)
                    {
                        candidateResult = standby->render->GetBuffer(standby->buffer.burst, &bytes);
                        if (SUCCEEDED(candidateResult))
                        {
                            candidateResult = active->stop();
                            if (FAILED(candidateResult)) (void)standby->render->ReleaseBuffer(0, 0);
                            else
                            {
                                std::swap(active, standby);
                                s.clock.beginRenderClockEpoch();
                                observeClock(2);
                                count = active->buffer.burst;
                                adopted = true;
                                handover = Handover::idle;
                            }
                        }
                    }
                    if (FAILED(candidateResult)) rejectHandover(candidateResult);
                    else if (!adopted) continue;
                }
            }
            if (!activeWake && !adopted) continue;
            // Decide before GetBuffer. No wait, silent substitution, extra
            // submission or cursor advance for any frames left until next wake.
            if (count && !s.config.exclusiveOutput && active->buffer.queue > active->buffer.burst
                && !adopted && handover == Handover::idle && !draining && !s.drainRequested.load()
                && !s.stopping.load() && !s.stopCapture.load()
                && SUCCEEDED(s.externalFault.load()) && SUCCEEDED(s.captureError.load()))
            {
                const auto ready = s.pipeline.readyPrefix(count, renderCursor.offset);
                const auto prefix = active->buffer.writablePrefix(padding, ready);
                if (prefix < count) s.sharedWriteDeferrals.fetch_add(1, std::memory_order_relaxed);
                count = prefix;
            }
            if (service) { service->countKnown = true; service->frames = count; }
            if (!count) continue;
            const auto acquireBuffer = [&] {
                if (service) { service->getCalled = true; service->getBeginQpc = s.deadlineTick(); }
                const auto result = adopted ? S_OK : active->render->GetBuffer(count, &bytes);
                if (service) { service->getEndQpc = s.deadlineTick(); service->getResult = result; }
                return result;
            };
            const bool stageBeforeAcquire = s.config.exclusiveOutput;
            if (!stageBeforeAcquire && FAILED(hr = acquireBuffer())) break;
            const bool collectLineage = s.outputLineage.begin(count);
            auto* callbackTiming = collectTiming ? s.deadlineTiming.appendCallback(waitBeginQpc, wakeQpc,
                stageBeforeAcquire ? 0 : s.deadlineTick(), count, callbackClock) : nullptr;
            float* encodedChannels[2]{encodedSource[0].data(), encodedSource[1].data()};
            const bool measureInputQueue = s.deadlineTiming.enabled && !s.config.asioCaptureInput && !draining && !s.drainRequested.load();
            const auto filled = s.fillRenderPcm(renderCursor, encodedChannels, count, draining, collectTiming, service, measureInputQueue);
            bool fault = filled.fault;
            HRESULT reason = filled.reason;
            uint32_t encodedSignalFrames = 0;
            const auto byteCount = size_t(count) * outputFormat.blockAlign;
            const std::span<std::byte> payload{
                stageBeforeAcquire ? exclusiveStaging.data() : reinterpret_cast<std::byte*>(bytes), byteCount};
            const bool converted=codec.encode({encodedSource[0].data(),count},{encodedSource[1].data(),count},
                payload, outputFormat.type == PcmCodec::Type::signedInteger ? &encodedSignalFrames : nullptr);
            if (collectLineage)
                s.outputLineage.stageEncoded(payload, converted, converted ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
            const auto stagedTone = renderTestTone.stage(converted
                    ? std::span<const std::byte>{payload}
                    : std::span<const std::byte>{}, count, s.captureTestToneFrames.load(std::memory_order_relaxed));
            if (stageBeforeAcquire)
            {
                // Keep the native exclusive buffer held only for the copy and submission.
                hr = acquireBuffer();
                if (hr == AUDCLNT_E_BUFFER_ERROR)
                {
                    const auto allowRetry = [&]() noexcept
                    {
                        return converted && !fault && !draining && !s.stopping.load()
                            && !s.drainRequested.load() && !s.stopCapture.load()
                            && SUCCEEDED(s.externalFault.load()) && SUCCEEDED(s.captureError.load());
                    };
                    const auto rate = s.config.outputRate;
                    const auto timeoutMs = static_cast<DWORD>(std::clamp((2000ull * count + rate - 1) / rate, 20ull, 250ull));
                    hr = transport::retryExclusiveRenderBuffer(s.stopEvent.handle, active->event.handle,
                        timeoutMs, allowRetry, acquireBuffer, service ? &service->exclusiveRetryWait : nullptr);
                }
                if (FAILED(hr) || hr == S_FALSE)
                {
                    s.outputLineage.discardUnacquired();
                    if (hr == S_FALSE) hr = S_OK;
                    break;
                }
                if (callbackTiming) callbackTiming->bufferQpc = s.deadlineTick();
                if (converted) std::memcpy(bytes, payload.data(), payload.size());
            }
            const auto releaseBegin = collectLineage ? StartupOccupancy::tick() : 0;
            if (service) { service->releaseCalled = true; service->releaseBeginQpc = s.deadlineTick(); }
            const auto release = active->render->ReleaseBuffer(count, converted ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
            if (service)
            {
                service->releaseEndQpc = s.deadlineTick(); service->releaseResult = release;
                if (SUCCEEDED(release)) s.serviceHistory.releasedFrames += count;
                service->releasedFramesAfter = s.serviceHistory.releasedFrames;
            }
            const auto releaseEnd = collectLineage ? StartupOccupancy::tick() : 0;
            s.outputLineage.commit(release, releaseBegin, releaseEnd);
            s.observeClippedSamples(codec.statistics().clippedSamples);
            if (!converted) ++s.conversionFailures;
            // Measure on the render owner even if the fault-diagnostic tail
            // freezes. Skip prefill, unsuccessful releases and stop drain.
            const bool measureSubmission = s.deadlineTiming.enabled && SUCCEEDED(release) && !draining && !s.drainRequested.load();
            const auto submissionTick = (callbackTiming || measureSubmission) ? s.deadlineTick() : 0;
            if (measureSubmission)
            {
                if (s.previousSubmissionTick > 0 && submissionTick > s.previousSubmissionTick)
                {
                    const auto gap = submissionTick - s.previousSubmissionTick;
                    ++s.submissionIntervals;
                    s.totalSubmissionTicks += uint64_t(gap);
                    s.longestSubmissionGap = std::max(s.longestSubmissionGap, gap);
                }
                s.previousSubmissionTick = submissionTick;
            }
            if (callbackTiming)
            {
                callbackTiming->releaseQpc = submissionTick; // Finish the faulting callback, then retain it through drain.
                s.deadlineTiming.firstSourceStarvation.finishCallback(*callbackTiming);
            }
            if (FAILED(release)) { hr = release; break; }
            if (encodedSignalFrames) s.renderEncodedSignalFrames.fetch_add(encodedSignalFrames, std::memory_order_relaxed);
            if (stagedTone.frames) s.renderTestToneFrames.fetch_add(stagedTone.frames, std::memory_order_relaxed);
            for (size_t channel = 0; channel < stagedTone.isolatedEnd.size(); ++channel)
                if (const auto end = stagedTone.isolatedEnd[channel])
                    s.renderTestIsolatedEnd[channel].store(end, std::memory_order_relaxed);
            const float* traceChannels[2]{encodedSource[0].data(), encodedSource[1].data()};
            // Preserve the original post-ReleaseBuffer submission boundary.
            s.recordRenderSubmission(renderCursor, traceChannels, count, converted, filled);
            if (adopted)
            {
                publishClient();
                // A stopped client can become the reverse standby only after
                // clearing its old stream-relative position and audio queue.
                uint32_t standbyFrames = 0;
                if (!fault && converted && SUCCEEDED(standby->client->Reset()))
                    standbyFrames = standby->capacity;
                else
                {
                    standby->retire();
                    standby = nullptr;
                }
                s.finishSharedMode(fault || !converted ? (FAILED(reason) ? reason : E_ABORT) : S_OK, standbyFrames);
            }
            if (!converted) { fault=true; reason=E_FAIL; s.stopCapture=true; }
            if (fault && !draining)
            {
                UINT64 position = 0, qpc = 0;
                hr = active->clock->GetPosition(&position, (s.trace.active || s.config.experimentalClockRate || defaultDriverClock) ? &qpc : nullptr);
                s.clock.observeRenderClock(position, active->frequency, qpc, hr == S_OK);
                s.trace.drainObservation(position, qpc, hr);
                if (FAILED(hr)) break;
                // Wait on hardware events, never on DSP. Conservatively drain
                // the queued endpoint plus the entire ramp. Small endpoint
                // callbacks can need more than two buffers to submit it all.
                drainPosition = position + static_cast<UINT64>(std::ceil(double(faultDrainFrames(active->buffer.queue)) * double(active->frequency) / s.config.outputRate));
                drainStart = GetTickCount64(); draining = true;
                drainReason = reason;
                if (FAILED(reason)) { int32_t expected = 0; s.renderError.compare_exchange_strong(expected, reason); }
                s.stopCapture = true;
            }
        }
        observeClock(4);
        const auto stopped = active->stop();
        if (FAILED(stopped) && !FAILED(hr)) hr = stopped;
        return hr;
    };
    const HRESULT hr = startupResult(body());
    if (s.sharedModeSlot.exchange(State::SharedModeSlot::closed) == State::SharedModeSlot::pending)
        s.finishSharedMode(FAILED(hr) ? hr : E_ABORT, 0);
    if (FAILED(hr)) { int32_t expected = 0; s.renderError.compare_exchange_strong(expected, hr); }
    s.renderPhase = FAILED(s.renderError.load()) ? Phase::failed : Phase::stopped;
    if (FAILED(hr)) { s.stopping = true; SetEvent(s.stopEvent.handle); }
}
void WasapiBackend::renderAsioMain()
{
    auto& s = *state;
    // captureMain has published its prepared bridge, but will not Start until
    // this exact native output is ready. All driver lifetime calls stay here.
    struct Context
    {
        State* state = nullptr;
        State::RenderCursor cursor;
        State::RenderFill filled;
        const float* pcm[2]{};
        transport::RenderCallbackTiming* timing = nullptr;
        Event done{true};
        std::atomic<uint64_t> lastCallbackAt{0};
        std::atomic<bool> drainBegun{false};
        std::atomic<int32_t> finalReason{S_OK};
        uint64_t drainRequiredFrames = 0, drainSubmittedFrames = 0;
        bool pending = false, draining = false, complete = false;
        bool firstInput = true, discardOutput = false;
        int32_t drainReason = S_OK;
        static bool input(void* opaque,const float* const pcm[2],uint32_t count) noexcept
        {
            auto& context=*static_cast<Context*>(opaque); auto& state=*context.state;
            if (count!=state.config.outputPeriodFrames || !pcm || !pcm[0] || !pcm[1]) return false;
            // Adapter has bypassed decode of ASIO's undefined initial input.
            // Do not count/publish its replacement zeros as acquired programme.
            if (context.firstInput) { context.firstInput=false; context.discardOutput=true; return true; }
            if (context.draining || context.complete || state.stopping.load() || state.stopCapture.load()
                || FAILED(state.externalFault.load()) || state.drainRequested.load()) return true;
            if (!state.asioInput.accept(pcm,count))
            { state.captureError=E_FAIL; return false; }
            double energy=0; uint64_t signal=0, peakFrames=0;
            for (uint32_t n=0;n<count;++n)
            {
                energy+=double(pcm[0][n])*pcm[0][n]+double(pcm[1][n])*pcm[1][n];
                const auto peak = std::max(std::abs(pcm[0][n]), std::abs(pcm[1][n]));
                signal += peak > 1.0e-7;
                peakFrames += peak > transport::inputTestTonePeakCap;
            }
            state.captureSignalEnergy.store(state.captureSignalEnergy.load()+energy);
            state.captureSignalFrames.fetch_add(signal);
            state.observeTestInput(pcm, count, energy, signal != 0, peakFrames);
            state.asioAcceptedInput.fetch_add(count);
            return true;
        }
        static bool render(void* opaque, float* const output[2], uint32_t count) noexcept
        {
            auto& context = *static_cast<Context*>(opaque);
            auto& state = *context.state;
            if (context.pending || !output || !output[0] || !output[1]
                || count != state.config.outputPeriodFrames || !count || count > 8192) return false;
            context.lastCallbackAt.store(GetTickCount64(), std::memory_order_release);
            // Driver faults do not re-enter this callback. Normal drain keeps
            // returning true so the native adapter submits the 64-sample ramp.
            if (context.complete || state.stopping.load(std::memory_order_acquire))
            {
                for (int channel = 0; channel < 2; ++channel) std::fill_n(output[channel], count, 0.0f);
                return true;
            }
            if (context.discardOutput)
            {
                context.discardOutput=false;
                if (!FAILED(state.externalFault.load()) && !FAILED(state.captureError.load()) && !state.drainRequested.load())
                {
                    for (int channel=0;channel<2;++channel) std::fill_n(output[channel],count,0.f);
                    return true; // No source/worker publication or DSP submission.
                }
                // Fault/drain remains authoritative even on the first callback.
            }
            if (context.draining)
            {
                if (FAILED(state.externalFault.load())) context.drainReason = state.externalFault.load();
                else if (FAILED(state.captureError.load())) context.drainReason = state.captureError.load();
            }
            const bool collectTiming = state.deadlineTiming.enabled && !state.deadlineTiming.frozen;
            context.timing = nullptr;
            if (collectTiming)
            {
                if (state.deadlineTiming.callbackTotal == 0) state.renderTimingThreadId = GetCurrentThreadId();
                const auto now = state.deadlineTick();
                // No ASIO timestamp is passed off as WASAPI/QPC chronology.
                context.timing = state.deadlineTiming.appendCallback(0, now, now, count, {});
            }
            context.filled = state.fillRenderPcm(context.cursor, output, count, context.draining, collectTiming);
            context.pcm[0] = output[0]; context.pcm[1] = output[1]; context.pending = true;
            if (context.filled.fault && !context.draining)
            {
                context.draining = true; context.drainReason = context.filled.reason;
                state.stopCapture.store(true, std::memory_order_release);
                context.drainBegun.store(true, std::memory_order_release);
            }
            if (FAILED(context.drainReason))
            {
                int32_t expected = 0; state.renderError.compare_exchange_strong(expected, context.drainReason);
            }
            return true;
        }
        static void submitted(void* opaque, bool succeeded, uint32_t count, uint32_t programmeFrames) noexcept
        {
            auto& context = *static_cast<Context*>(opaque);
            auto& state = *context.state;
            if (context.timing)
            {
                context.timing->releaseQpc = state.deadlineTick();
                state.deadlineTiming.firstSourceStarvation.finishCallback(*context.timing);
                context.timing = nullptr;
            }
            if (!context.pending) return; // Native failure may precede Render.
            context.pending = false;
            if (!succeeded || count != state.config.outputPeriodFrames)
            {
                context.cursor.submittedPeakContinuous = false;
                state.renderPeakValid.store(false, std::memory_order_relaxed);
                return; // No successful-submission receipt or PCM claim.
            }
            if (programmeFrames) state.renderEncodedSignalFrames.fetch_add(programmeFrames, std::memory_order_relaxed);
            state.recordRenderSubmission(context.cursor, context.pcm, count, true, context.filled);
            if (context.draining && !context.complete)
            {
                context.drainSubmittedFrames += count;
                if (context.drainSubmittedFrames >= context.drainRequiredFrames)
                {
                    // Conservative callback progress plus reported native
                    // output latency; not an ASIO timestamp or acoustic proof.
                    context.complete = true;
                    context.finalReason.store(context.drainReason, std::memory_order_release);
                    state.drainCompleted.store(true, std::memory_order_release);
                    SetEvent(context.done.handle);
                }
            }
        }
    } context;
    context.state = &s;
    Apartment apartment;
    auto body = [&]() -> HRESULT
    {
        if (FAILED(apartment.hr)) return apartment.hr;
        if (!context.done.handle) return HRESULT_FROM_WIN32(GetLastError());
        const auto count = s.config.outputPeriodFrames;
        if (!s.pipeline.acceptsBurst(count)
            || (!s.config.asioCaptureInput && s.config.targetInputFrames < requiredPrefill(count, s.inputRate.load(), s.config.outputRate)))
            return AUDCLNT_E_BUFFER_SIZE_ERROR;
        AsioOutput output;
        AsioOutput::Config configuration;
        configuration.driverId = s.config.asioDriverId; configuration.sampleRate = s.config.outputRate;
        configuration.frames = count; configuration.leftChannel = s.config.asioLeftChannel;
        configuration.rightChannel = s.config.asioRightChannel; configuration.format = s.config.outputFormat;
        configuration.integerDither = s.config.integerDither;
        configuration.reopenGuard = s.config.asioRecoveryGuard;
        configuration.captureInput=s.config.asioCaptureInput;
        configuration.inputLeftChannel=s.config.asioInputLeftChannel; configuration.inputRightChannel=s.config.asioInputRightChannel;
        configuration.discardInitialInput=s.config.asioCaptureInput;
        std::string error;
        const auto opened = openAsioAfterEntryPermission(s.stopEvent.handle, s.config.entryGate, s.renderArmed, [&]() -> int32_t
        {
            return output.open(configuration, Context::render, &context, error, Context::submitted,
                s.config.asioCaptureInput ? Context::input : nullptr) ? S_OK
                : FAILED(output.errorCode()) ? output.errorCode() : E_FAIL;
        });
        if (FAILED(opened)) return opened;
        const auto& info = output.info();
        if (info.currentRate != double(s.config.outputRate)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        const auto channel = [&](uint32_t index) -> const AsioChannelInfo*
        {
            for (const auto& item : info.channels) if (item.index == index) return &item;
            return nullptr;
        };
        const auto* left = channel(s.config.asioLeftChannel); const auto* right = channel(s.config.asioRightChannel);
        if (!left || !right || !left->containerBits || !left->validBits
            || left->containerBits != right->containerBits || left->validBits != right->validBits
            || left->floating != right->floating) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        s.outputBits = left->containerBits; s.outputValid = left->validBits; s.outputFloat = left->floating;
        s.outputDither = s.config.integerDither && !left->floating;
        s.asioOutputLatency = info.outputLatencyFrames; s.asioOutputLatencyKnown = info.outputLatencyKnown;
        s.asioMinFrames = info.minFrames; s.asioMaxFrames = info.maxFrames; s.asioPreferredFrames = info.preferredFrames;
        s.asioGranularity = info.granularity; s.asioNativeType = left->nativeType;
        if (s.config.asioCaptureInput)
        {
            const auto l=s.config.asioInputLeftChannel,r=s.config.asioInputRightChannel;
            if (l>=info.inputChannels.size() || r>=info.inputChannels.size()) return E_BOUNDS;
            const auto& in=info.inputChannels[l]; const auto& other=info.inputChannels[r];
            if (!in.containerBits || !in.validBits || in.nativeType!=other.nativeType
                || !s.asioInput.prepare(count)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
            s.inputRate=s.config.outputRate; s.captureSize=count; s.inputPeriod=count;
            s.captureTestTone.prepare(s.config.outputRate);
            s.inputBits=in.containerBits; s.inputValid=in.validBits; s.inputFloat=in.floating;
            s.inputChannels=2; s.inputChannelMask=0; s.inputExclusive=false;
            s.asioInputLatency=info.inputLatencyFrames; s.asioInputLatencyKnown=info.inputLatencyKnown;
            s.asioInputPadding=s.asioInput.paddingFrames();
            s.capturePrepared.store(true,std::memory_order_release);
        }
        // Without known native output latency we cannot promise bounded normal
        // drain. Reject before Start instead of inventing presentation progress.
        if (!info.outputLatencyKnown) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        context.drainRequiredFrames = uint64_t(faultDrainFrames(count)) + info.outputLatencyFrames;
        if (context.drainRequiredFrames >= uint64_t(s.config.outputRate) * 2)
            return AUDCLNT_E_BUFFER_SIZE_ERROR; // Existing two-second drain budget.
        s.renderSize = count; s.actualPeriod = count; s.outputClientRate = s.config.outputRate;
        if (!output.faultEvent()) return E_HANDLE;
        // No ASIO systemTime is relabeled as a WASAPI/QPC clock fit. Duplex
        // packetization has no independent source clock or drift controller.
        if (!s.config.asioCaptureInput) s.clock.observeRenderClock(0, 0, 0, false);
        if (s.stopping.load() || s.stopCapture.load()) return E_ABORT;
        if (!output.start(error)) return FAILED(output.errorCode()) ? output.errorCode() : E_FAIL;
        HRESULT result = S_OK;
        if (FAILED(output.errorCode())) result = output.errorCode();
        else
        {
            s.renderStarted.store(true, std::memory_order_release); s.renderPhase = Phase::active;
            if (s.config.asioCaptureInput) { s.captureStarted=true; s.capturePhase=Phase::active; }
            SetEvent(s.renderStartedEvent.handle);
            const auto startedAt = GetTickCount64();
            uint64_t drainStartedAt = 0;
            HANDLE waits[]{s.stopEvent.handle, output.faultEvent(), context.done.handle};
            while (!s.stopping.load(std::memory_order_acquire))
            {
                s.observeClippedSamples(output.clippedSamples()); s.conversionFailures = output.conversionFailures();
                const auto wait = MsgWaitForMultipleObjects(3, waits, FALSE, 100, QS_ALLINPUT);
                if (wait == WAIT_OBJECT_0) break;
                if (wait == WAIT_OBJECT_0 + 1)
                { result = FAILED(output.errorCode()) ? output.errorCode() : E_FAIL; break; }
                if (wait == WAIT_OBJECT_0 + 2)
                { result = context.finalReason.load(std::memory_order_acquire); break; }
                if (wait == WAIT_OBJECT_0 + 3)
                {
                    MSG message{};
                    for (int remaining = 64; remaining > 0 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); --remaining)
                    { TranslateMessage(&message); DispatchMessageW(&message); }
                }
                else if (wait != WAIT_TIMEOUT) { result = HRESULT_FROM_WIN32(GetLastError()); break; }
                const auto now = GetTickCount64();
                const auto callbackAt = context.lastCallbackAt.load(std::memory_order_acquire);
                const auto progressAt = callbackAt ? callbackAt : startedAt;
                if (now >= progressAt && now - progressAt >= 2000)
                { result = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
                if (context.drainBegun.load(std::memory_order_acquire))
                {
                    if (!drainStartedAt) drainStartedAt = now;
                    if (now >= drainStartedAt && now - drainStartedAt >= 2000)
                    { result = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
                }
            }
        }
        // Callback/context/IPC lifetimes remain live until native stop/dispose
        // completes. RouteProcess already contains a driver that blocks stop.
        output.stop();
        s.observeClippedSamples(output.clippedSamples()); s.conversionFailures = output.conversionFailures();
        if (FAILED(output.errorCode()) && !FAILED(result)) result = output.errorCode();
        return result;
    };
    HRESULT result = S_OK;
    try { result = body(); }
    catch (const std::bad_alloc&) { result = E_OUTOFMEMORY; }
    catch (...) { result = E_FAIL; }
    if (result == E_ABORT && s.stopping.load() && !s.renderStarted.load()) result = S_OK;
    if (FAILED(result)) { int32_t expected = 0; s.renderError.compare_exchange_strong(expected, result); }
    s.renderPhase = FAILED(s.renderError.load()) ? Phase::failed : Phase::stopped;
    if (s.config.asioCaptureInput)
    {
        if (FAILED(result)) { int32_t expected=0; s.captureError.compare_exchange_strong(expected,result); }
        s.capturePhase=FAILED(s.captureError.load()) ? Phase::failed : Phase::stopped;
    }
    if (FAILED(result)) { s.stopping = true; SetEvent(s.stopEvent.handle); }
}
WasapiBackend::Diagnostics WasapiBackend::diagnostics() const noexcept
{
    const auto& s = *state;
    // Each writer publishes its error before its terminal phase. Observe phases
    // first so a terminal observation cannot pair with an older success error.
    // This does not make the other independent diagnostic fields coherent.
    const auto modeSlot = s.sharedModeSlot.load(std::memory_order_acquire);
    const auto modeCompleted = s.sharedModeCompleted.load(std::memory_order_acquire);
    const auto capturePhase = s.capturePhase.load(), renderPhase = s.renderPhase.load();
    const auto firstPacket = s.firstCapturePacketDiscontinuity.load(std::memory_order_acquire);
    const auto beforeRender = s.discontinuitiesBeforeRenderStart.load();
    Diagnostics result{s.captureError.load(),s.renderError.load(),s.inputRate.load(),s.captureSize.load(),s.renderSize.load(),s.actualPeriod.load(),s.outputClientRate.load(),
        beforeRender + s.discontinuitiesAfterRenderStart.load(),s.timestampErrors.load(),s.misses.load(),s.dropped.load(),
        s.drainCompleted.load(),s.outputBits.load(),s.outputValid.load(),s.outputFloat.load(),s.outputDither.load(),s.clipped.load(),s.conversionFailures.load(),
        s.keepAliveError.load(),s.keepAliveSize.load(),s.keepAliveSubmitted.load(),s.emptyCapturePolls.load(),s.captureProgressTimeouts.load(),s.keepAliveRunning.load(),
        capturePhase,renderPhase,s.captureStarted.load(),s.renderStarted.load(),s.keepAliveStarted.load(),s.submittedDsp.load(),s.externalFault.load(),
        s.capturePrepared.load(std::memory_order_acquire) && !s.config.asioCaptureInput ? s.clock.diagnostics() : ClockBridge::Diagnostics{},
        s.captureSignalEnergy.load(std::memory_order_relaxed), s.renderSignalEnergy.load(std::memory_order_relaxed),
        s.captureSignalFrames.load(std::memory_order_relaxed), s.renderSignalFrames.load(std::memory_order_relaxed),
        s.renderEncodedSignalFrames.load(std::memory_order_relaxed),
        s.captureRecoveries.load(std::memory_order_relaxed), s.captureConcealedFrames.load(std::memory_order_relaxed), s.captureFault()};
    result.discontinuitiesBeforeRenderStart = beforeRender;
    result.captureWaveformConcealedFrames = s.captureWaveformConcealedFrames.load(std::memory_order_relaxed);
    result.stoppedOnActiveDeadline = s.stoppedOnActiveDeadline.load(std::memory_order_relaxed);
    result.sharedWriteDeferrals = s.sharedWriteDeferrals.load(std::memory_order_relaxed);
    result.graphCandidateDeadlineMisses = s.candidateMisses.load(std::memory_order_relaxed);
    result.graphCandidateLateDropped = s.candidateDropped.load(std::memory_order_relaxed);
    result.firstCapturePacketDiscontinuity = firstPacket;
    if (s.capturePrepared.load(std::memory_order_acquire) && !s.config.asioCaptureInput) result.source = s.clock.metadata();
    const auto duckingState = s.outputDuckingState.load(std::memory_order_acquire);
    result.outputDucking = {duckingState, duckingState == OutputDuckingState::notAttempted
        ? 0 : s.outputDuckingError.load(std::memory_order_relaxed)};
    result.startupOutputEffects = s.startupOutputEffects.load(std::memory_order_acquire);
    result.renderPeakObserved = s.renderPeakObserved.load(std::memory_order_acquire);
    result.renderPeakValid = s.renderPeakValid.load(std::memory_order_relaxed);
    result.renderSamplePeak = s.renderSamplePeak.load(std::memory_order_relaxed);
    result.renderEstimatedPeak = s.renderEstimatedPeak.load(std::memory_order_relaxed);
    const auto clipTick = s.lastClippingTick.load(std::memory_order_relaxed);
    const auto estimatedTick = s.lastEstimatedOverloadTick.load(std::memory_order_acquire);
    const auto now = GetTickCount64();
    const auto recent = [now](uint64_t tick) { return tick != 0 && tick <= now && now - tick < 2000; };
    result.renderRecentClipping = recent(clipTick);
    result.renderRecentEstimatedOverload = result.renderPeakValid && recent(estimatedTick);
    if (result.renderRecentEstimatedOverload)
        result.renderLatestOverloadPeak = s.renderLatestOverloadPeak.load(std::memory_order_relaxed);
    result.capturePrepared = s.capturePrepared.load(std::memory_order_acquire);
    result.renderArmed = s.renderArmed.load(std::memory_order_acquire);
    result.inputChannels = s.inputChannels.load(std::memory_order_relaxed);
    result.inputChannelMask = s.inputChannelMask.load(std::memory_order_relaxed);
    result.inputStereoDownmix = s.config.stereoDownmix && result.inputChannels > 2;
    result.inputContainerBits = s.inputBits.load(std::memory_order_relaxed);
    result.inputValidBits = s.inputValid.load(std::memory_order_relaxed);
    result.inputIsFloat = s.inputFloat.load(std::memory_order_relaxed);
    result.inputExclusive = s.inputExclusive.load(std::memory_order_relaxed);
    result.requestedInputPeriodFrames = s.config.inputPeriodFrames;
    result.requestedInputSampleRate = s.config.inputSampleRate;
    result.actualInputPeriodFrames = s.inputPeriod.load(std::memory_order_relaxed);
    result.asioOutputLatencyFrames = s.asioOutputLatency.load(std::memory_order_relaxed);
    result.asioOutputLatencyKnown = s.asioOutputLatencyKnown.load(std::memory_order_relaxed);
    result.asioMinFrames = s.asioMinFrames.load(std::memory_order_relaxed);
    result.asioMaxFrames = s.asioMaxFrames.load(std::memory_order_relaxed);
    result.asioPreferredFrames = s.asioPreferredFrames.load(std::memory_order_relaxed);
    result.asioGranularity = s.asioGranularity.load(std::memory_order_relaxed);
    result.asioNativeType = s.asioNativeType.load(std::memory_order_relaxed);
    result.asioCaptureInput=s.config.asioCaptureInput;
    result.captureTestObservedFrames = s.captureTestObservedFrames.load(std::memory_order_acquire);
    result.captureTestPeakFrames = s.captureTestPeakFrames.load(std::memory_order_relaxed);
    for (size_t channel = 0; channel < result.captureTestIsolatedEnd.size(); ++channel)
        result.captureTestIsolatedEnd[channel] = s.captureTestIsolatedEnd[channel].load(std::memory_order_relaxed);
    result.captureTestToneFrames = s.captureTestToneFrames.load(std::memory_order_relaxed);
    result.renderTestToneFrames = s.renderTestToneFrames.load(std::memory_order_relaxed);
    for (size_t channel = 0; channel < result.renderTestIsolatedEnd.size(); ++channel)
        result.renderTestIsolatedEnd[channel] = s.renderTestIsolatedEnd[channel].load(std::memory_order_relaxed);
    result.asioInputLatencyKnown=s.asioInputLatencyKnown.load(); result.asioInputLatencyFrames=s.asioInputLatency.load();
    result.asioInputPaddingFrames=s.asioInputPadding.load(); result.asioAcceptedInputFrames=s.asioAcceptedInput.load();
    result.activeRawOutput = s.activeRawOutput.load(std::memory_order_acquire);
    result.silentPrefillEnabled = s.silentPrefillEnabled.load(std::memory_order_acquire);
    result.sharedCaptureTimedPolls = s.sharedCaptureTimedPolls.load(std::memory_order_relaxed);
    result.sharedCaptureEmptyTimedPolls = s.sharedCaptureEmptyTimedPolls.load(std::memory_order_relaxed);
    result.sharedCaptureTimedFrames = s.sharedCaptureTimedFrames.load(std::memory_order_relaxed);
    result.wasapiOutputStreamLatency100ns = s.wasapiOutputStreamLatency100ns.load(std::memory_order_relaxed);
    if (modeSlot == State::SharedModeSlot::pending)
    {
        result.sharedModeSequence = s.sharedModeRequest.load(std::memory_order_relaxed);
        result.sharedModeResult = E_PENDING;
    }
    else
    {
        result.sharedModeSequence = modeCompleted;
        result.sharedModeResult = s.sharedModeResult.load(std::memory_order_relaxed);
    }
    if (modeSlot == State::SharedModeSlot::ready && capturePhase == Phase::active && renderPhase == Phase::active
        && !s.stopping.load() && !s.stopCapture.load() && !s.drainRequested.load() && SUCCEEDED(result.externalFault))
        result.sharedModeBufferFrames = s.sharedModeBufferFrames.load(std::memory_order_relaxed);
    result.sharedModeReady = result.sharedModeBufferFrames != 0;
    // Independent loads may span callbacks. Raw samples are a known lower
    // bound of this estimator; preserve that bound without claiming coherence.
    result.renderEstimatedPeak = std::max(result.renderEstimatedPeak, result.renderSamplePeak);
    return result;
}
int32_t WasapiBackend::openAsioAfterEntryPermission(HANDLE stop, HANDLE gate, std::atomic<bool>& armed,
    const std::function<int32_t()>& open, DWORD timeout)
{
    if (!stop || !open) return E_INVALIDARG;
    if (gate)
    {
        armed.store(true, std::memory_order_release);
        const auto permitted = waitForEntryGate(stop, gate, timeout);
        armed.store(false, std::memory_order_release);
        if (FAILED(permitted)) return permitted;
    }
    // Stop wins even if it arrives just after permission was observed.
    const auto stopped = WaitForSingleObject(stop, 0);
    if (stopped == WAIT_OBJECT_0) return E_ABORT;
    if (stopped != WAIT_TIMEOUT) return HRESULT_FROM_WIN32(GetLastError());
    return open();
}
int32_t WasapiBackend::validateRoute(const Config& config, Config& canonical, UnavailableEndpoint* unavailable)
{
    if (unavailable) *unavailable = UnavailableEndpoint::none;
    const bool asio = config.outputBackend == OutputBackend::asio;
    if (!validOutputBackend(config.outputBackend) || (asio && !validAsioConfig(config))
        || (!asio && (config.asioRecoveryGuard.enabled || config.asioCaptureInput))
        || (!config.asioCaptureInput && config.captureId.empty()) || (!asio && config.renderId.empty()) || (config.rawOutput && config.exclusiveOutput)
        || (config.exclusiveInput && (config.loopback || config.stereoDownmix)) || config.inputPeriodFrames > 8192
        || (config.inputPcm24In32 && (!config.exclusiveInput || config.loopback))
        || (config.inputSampleRate && (!config.exclusiveInput || config.loopback || !transport::supportedSampleRate(config.inputSampleRate)))
        || (!config.exclusiveInput && config.inputPeriodFrames != 0)
        || (config.entryGate && ((!asio && !config.exclusiveOutput) || config.rawOutput))
        || !validOutputSampleFormat(config.outputFormat)
        || (config.highQualitySrc && (config.retainStartupReserve || config.experimentalClockRate))) return E_INVALIDARG;
    if (config.highQualitySrc && (!highQualityOutputAvailable(config.outputRate)
        || (config.outputRate != 44100 && (!config.exclusiveInput || !config.exclusiveOutput)))) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (config.asioCaptureInput && config.systemTargetRenderId.empty())
    {
        // No MM identity exists for this selected native input pair. Driver
        // descriptors/formats are checked by the single owner during open.
        canonical=config; return S_OK;
    }
    Apartment apartment;
    if (FAILED(apartment.hr)) return apartment.hr;
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) return hr;
    canonical = config;
    auto check = [&](const std::wstring& id, EDataFlow expected, std::wstring& result) -> HRESULT
    {
        ComPtr<IMMDevice> device; ComPtr<IMMEndpoint> endpoint;
        HRESULT error = enumerator->GetDevice(id.c_str(), &device);
        if (FAILED(error)) return error;
        DWORD stateFlags = 0;
        if (FAILED(error = device->GetState(&stateFlags))) return error;
        if (!(stateFlags & DEVICE_STATE_ACTIVE)) return AUDCLNT_E_DEVICE_INVALIDATED;
        if (FAILED(error = device.As(&endpoint))) return error;
        EDataFlow flow = eAll;
        if (FAILED(error = endpoint->GetDataFlow(&flow))) return error;
        if (flow != expected) return E_INVALIDARG;
        LPWSTR identity = nullptr;
        if (FAILED(error = device->GetId(&identity))) return error;
        result = identity; CoTaskMemFree(identity); return S_OK;
    };
    const auto endpointFailure = [&](HRESULT error, UnavailableEndpoint side)
    {
        if (unavailable && (error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || error == AUDCLNT_E_DEVICE_INVALIDATED)) *unavailable = side;
        return error;
    };
    if (!config.asioCaptureInput
        && FAILED(hr = check(config.captureId, config.loopback ? eRender : eCapture, canonical.captureId)))
        return endpointFailure(hr, UnavailableEndpoint::input);
    // An ASIO CLSID and channel pair are a separate identity namespace. The
    // optional renderId is retained metadata, never passed to IMMDevice for ASIO.
    if (!asio)
    {
        if (FAILED(hr = check(config.renderId, eRender, canonical.renderId)))
            return endpointFailure(hr, UnavailableEndpoint::output);
        if (_wcsicmp(canonical.captureId.c_str(), canonical.renderId.c_str()) == 0) return E_INVALIDARG;
    }
    else if (!config.systemTargetRenderId.empty())
    {
        // Logical entry/handback MM pairing only. A native input retains an
        // empty captureId; never initialize/probe an ASIO driver before grant.
        if (FAILED(hr = check(config.systemTargetRenderId, eRender, canonical.systemTargetRenderId))
            || FAILED(hr = check(config.systemFallbackRenderId, eRender, canonical.systemFallbackRenderId))) return hr;
        if (_wcsicmp(canonical.systemTargetRenderId.c_str(), canonical.systemFallbackRenderId.c_str()) == 0) return E_INVALIDARG;
    }
    if (config.highQualitySrc || config.exclusiveInput || config.stereoDownmix)
    {
        ComPtr<IAudioClient> input;
        if (FAILED(hr=activate(canonical.captureId,config.loopback?eRender:eCapture,input)))
            return endpointFailure(hr, UnavailableEndpoint::input);
        WAVEFORMATEX* mix=nullptr;
        if ((!config.exclusiveInput || !config.inputSampleRate)
            && FAILED(hr=input->GetMixFormat(&mix))) return hr;
        const std::unique_ptr<WAVEFORMATEX,decltype(&CoTaskMemFree)> owned(mix,&CoTaskMemFree);
        PcmCodec::Format format;
        if (config.exclusiveInput)
        {
            WAVEFORMATEXTENSIBLE wave{};
            if (FAILED(hr=selectExclusiveCaptureFormat(*input.Get(),mix,config.inputSampleRate,config.inputPcm24In32,wave,format))) return hr;
            REFERENCE_TIME period=0;
            if (FAILED(hr=exclusiveCapturePeriod(*input.Get(),format.sampleRate,config.inputPeriodFrames,period))) return hr;
        }
        else if (!decodeWaveFormat(mix,format, config.stereoDownmix ? PcmCodec::DecodePolicy::surroundToStereo : PcmCodec::DecodePolicy::stereoOnly)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (config.highQualitySrc)
        {
            const auto minimum=requiredPrefill(config.outputPeriodFrames,format.sampleRate,config.outputRate,true);
            if (!minimum) return AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (config.targetInputFrames<minimum || config.targetInputFrames>65536) return AUDCLNT_E_BUFFER_SIZE_ERROR;
        }
        else
        {
            const auto minimum=requiredPrefill(config.outputPeriodFrames,format.sampleRate,config.outputRate);
            if (!minimum) return AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (config.targetInputFrames<minimum) return AUDCLNT_E_BUFFER_SIZE_ERROR;
        }
        // No Initialize/Start here. Capture setup rechecks the current format,
        // then render setup checks the device's actual negotiated burst.
    }
    return S_OK;
}
bool WasapiBackend::inspectCaptureCapacity(const std::wstring& endpoint, const std::wstring& jsonFile)
{
    Apartment apartment;
    if (FAILED(apartment.hr) || endpoint.empty() || std::filesystem::exists(jsonFile)) return false;
    std::ofstream file(std::filesystem::path(jsonFile), std::ios::binary);
    if (!file) return false;
    file << "{\"endpoint\":" << quoted(utf8(endpoint.c_str())) << ",\"audioStarted\":false,\"pcmRead\":false,\"variants\":[";
    bool successful = true;
    for (int variant = 0; variant < 3; ++variant)
    {
        if (variant) file << ',';
        Event event;
        ComPtr<IAudioClient> client;
        HRESULT hr = event.handle ? activate(endpoint, eCapture, client) : HRESULT_FROM_WIN32(GetLastError());
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
        const std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(mix, &CoTaskMemFree);
        const uint32_t rate = mix ? mix->nSamplesPerSec : 0;
        const REFERENCE_TIME duration = variant == 0 || !rate ? 0 : variant == 1
            ? static_cast<REFERENCE_TIME>((uint64_t(4096) * 10000000ull + rate - 1) / rate) : 2500000;
        REFERENCE_TIME normal = 0, minimum = 0, latency = 0;
        UINT32 capacity = 0;
        HRESULT periodResult = E_FAIL, latencyResult = E_FAIL, capacityResult = E_FAIL;
        if (SUCCEEDED(hr))
        {
            periodResult = client->GetDevicePeriod(&normal, &minimum);
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, duration, 0, mix, nullptr);
            if (SUCCEEDED(hr)) hr = client->SetEventHandle(event.handle);
            if (SUCCEEDED(hr))
            {
                capacityResult = client->GetBufferSize(&capacity);
                latencyResult = client->GetStreamLatency(&latency);
            }
        }
        successful &= SUCCEEDED(hr) && SUCCEEDED(capacityResult) && capacity != 0;
        file << "{\"name\":\"" << (variant == 0 ? "minimum" : variant == 1 ? "prefill4096" : "retention250ms")
            << "\",\"rate\":" << rate << ",\"request100ns\":" << duration << ",\"initialiseHresult\":" << hr
            << ",\"capacityHresult\":" << capacityResult << ",\"capacityFrames\":" << capacity
            << ",\"periodHresult\":" << periodResult << ",\"defaultPeriod100ns\":" << normal
            << ",\"minimumPeriod100ns\":" << minimum << ",\"latencyHresult\":" << latencyResult << ",\"declaredLatency100ns\":" << latency << '}';
        // The stopped client is released before its event handle is closed.
    }
    file << "],\"claimLimit\":\"Initialisation capacity and declared latency only; no packet cadence, recorded PCM, end-to-end delay or no-loss qualification.\"}";
    return successful && bool(file);
}
bool WasapiBackend::inspectEndpoints(const std::wstring& path)
{
    Apartment apartment;
    if (FAILED(apartment.hr)) return false;
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDeviceCollection> devices;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))
        || FAILED(enumerator->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &devices))) return false;
    UINT count = 0; if (FAILED(devices->GetCount(&count))) return false;
    std::ofstream file(std::filesystem::path(path), std::ios::binary); if (!file) return false;
    file << "{\"streamsStarted\":false";
    for (EDataFlow defaultFlow : {eRender, eCapture})
    {
        file << (defaultFlow == eRender ? ",\"defaultRenderRoles\":[" : ",\"defaultCaptureRoles\":[");
        for (int role = 0; role < 3; ++role)
        {
            ComPtr<IMMDevice> selected; LPWSTR id = nullptr;
            HRESULT result = enumerator->GetDefaultAudioEndpoint(defaultFlow, static_cast<ERole>(role), &selected);
            if (SUCCEEDED(result)) result = selected->GetId(&id);
            if (role) file << ',';
            file << "{\"role\":" << role << ",\"hresult\":" << result << ",\"id\":" << quoted(id ? utf8(id) : std::string{}) << '}';
            CoTaskMemFree(id);
        }
        file << ']';
    }
    file << ",\"endpoints\":[";
    for (UINT i = 0; i < count; ++i)
    {
        ComPtr<IMMDevice> device; ComPtr<IMMEndpoint> endpoint; ComPtr<IPropertyStore> properties; ComPtr<IAudioClient> client;
        if (FAILED(devices->Item(i, &device))) return false;
        LPWSTR id = nullptr; if (FAILED(device->GetId(&id))) return false;
        const auto identity = utf8(id); CoTaskMemFree(id);
        PROPVARIANT name; PropVariantInit(&name);
        std::string friendly;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) && SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR) friendly = utf8(name.pwszVal);
        PropVariantClear(&name);
        EDataFlow flow = eAll;
        if (SUCCEEDED(device.As(&endpoint))) endpoint->GetDataFlow(&flow);
        const HRESULT activation = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (i) file << ',';
        file << "{\"id\":" << quoted(identity) << ",\"name\":" << quoted(friendly) << ",\"flow\":" << quoted(flow == eRender ? "render" : "capture") << ",\"activationHresult\":" << activation;
        if (SUCCEEDED(activation))
        {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&mix)))
            {
                PcmCodec::Format layout;
                const bool accepted=decodeWaveFormat(mix,layout);
                const bool clockAcceptsRate=transport::supportedSampleRate(mix->nSamplesPerSec);
                file << ",\"mixRate\":" << mix->nSamplesPerSec << ",\"mixChannels\":" << mix->nChannels << ",\"mixBits\":" << mix->wBitsPerSample << ",\"codecAcceptsMix\":" << (accepted ? "true" : "false") << ",\"bridgeAcceptsMix\":" << (accepted && clockAcceptsRate ? "true" : "false");
                CoTaskMemFree(mix);
            }
            REFERENCE_TIME normal = 0, minimum = 0;
            if (SUCCEEDED(client->GetDevicePeriod(&normal, &minimum))) file << ",\"defaultPeriod100ns\":" << normal << ",\"minimumPeriod100ns\":" << minimum;
            file << ",\"floatStereoSupport\":[";
            int entry = 0;
            for (uint32_t rate : audioSampleRates)
            {
                const auto format = floatStereo(rate); WAVEFORMATEX* closest = nullptr;
                const HRESULT shared = client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, &format.Format, &closest);
                CoTaskMemFree(closest);
                const HRESULT exclusive = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &format.Format, nullptr);
                if (entry++) file << ',';
                file << "{\"rate\":" << rate << ",\"sharedHresult\":" << shared << ",\"exclusiveHresult\":" << exclusive << '}';
            }
            file << ']';
            file << ",\"pcmSupport\":[";
            entry=0;
            for(uint32_t rate : audioSampleRates) for(unsigned candidate=1;candidate<outputCandidateCount;++candidate)
            {
                const auto layout=outputCandidates(rate,candidate);
                const auto wave=encodeWaveFormat(layout);
                WAVEFORMATEX* closest=nullptr;
                const auto shared=client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED,&wave.Format,&closest);
                CoTaskMemFree(closest);
                const auto exclusive=client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,&wave.Format,nullptr);
                if (entry++) file << ',';
                file << "{\"rate\":" << rate << ",\"containerBits\":" << layout.containerBits << ",\"validBits\":" << layout.validBits << ",\"sharedHresult\":" << shared << ",\"exclusiveHresult\":" << exclusive << '}';
            }
            file << ']';
        }
        file << '}';
    }
    file << "]}"; return bool(file);
}
}

#if defined(AURA_OUTPUT_LINEAGE_NATIVE_FIXTURE)
#include "../../tests/OutputLineageBackendProbe.inc"
#endif
