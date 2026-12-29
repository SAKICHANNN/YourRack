#include "AsioOutput.h"
#include "AsioSampleCodec.h"
#include "AudioThreadPriority.h"
#include "audio/SampleRates.h"
#include <objbase.h>
#include <iasiodrv.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include <thread>

#if defined(AURA_ASIO_NATIVE_FIXTURE)
namespace aura::test
{
// Linked only by the isolated native fixture; absent from the product build.
bool createAsioDriver(const std::wstring&, IASIO*&, std::string&);
}
#endif

#if defined(AURA_ASIO_INPUT_ISOLATION_PROBE)
namespace aura::test
{
// Opt-in real-driver diagnostic only. Never compiled into the product/fixture.
void observeAsioInput(void*, const void* const[2], const float* const[2],
                      uint32_t, long, bool, bool, uint32_t) noexcept;
}
#endif

#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
namespace aura::test
{
// Separate cold-bound collector; never cast the production backend Context.
void observeAsioRenderedPcm(const void* const[2], const float* const[2], const float* const[2],
    const void* const[2], uint32_t, uint32_t, uint32_t, int32_t, int32_t, long,
    bool, bool, bool, bool, bool) noexcept;
void finishAsioRenderedPcm(bool) noexcept;
}
#endif
namespace aura
{
namespace
{
// Covers provider activation through final Release, including explicit probes.
// The separate callback pointer remains live only while State can serve it.
struct ProviderOwnership
{
    inline static std::atomic_flag occupied = ATOMIC_FLAG_INIT;
    bool held = false;
    ProviderOwnership() = default;
    ProviderOwnership(const ProviderOwnership&) = delete;
    ProviderOwnership& operator=(const ProviderOwnership&) = delete;
    bool acquire() noexcept { return held = !occupied.test_and_set(std::memory_order_acquire); }
    ~ProviderOwnership() { if (held) occupied.clear(std::memory_order_release); }
};
struct Com
{
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Com() { if (SUCCEEDED(result)) CoUninitialize(); }
    bool valid() const { return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE; }
};
bool sampleFormat(long type, AsioSampleCodec::Format& f)
{
    f = {};
    switch (type)
    {
    case ASIOSTInt16MSB: case ASIOSTInt16LSB: f.containerBits = f.validBits = 16; break;
    case ASIOSTInt24MSB: case ASIOSTInt24LSB: f.containerBits = f.validBits = 24; break;
    case ASIOSTInt32MSB: case ASIOSTInt32LSB: f.containerBits = f.validBits = 32; break;
    case ASIOSTFloat32MSB: case ASIOSTFloat32LSB: f.containerBits = f.validBits = 32; f.floating = true; break;
    case ASIOSTFloat64MSB: case ASIOSTFloat64LSB: f.containerBits = f.validBits = 64; f.floating = true; break;
    case ASIOSTInt32MSB16: case ASIOSTInt32LSB16: f.containerBits = 32; f.validBits = 16; f.rightJustified = true; break;
    case ASIOSTInt32MSB18: case ASIOSTInt32LSB18: f.containerBits = 32; f.validBits = 18; f.rightJustified = true; break;
    case ASIOSTInt32MSB20: case ASIOSTInt32LSB20: f.containerBits = 32; f.validBits = 20; f.rightJustified = true; break;
    case ASIOSTInt32MSB24: case ASIOSTInt32LSB24: f.containerBits = 32; f.validBits = 24; f.rightJustified = true; break;
    default: return false; // DSD/unknown representations are never PCM.
    }
    f.bigEndian = type < ASIOSTInt16LSB;
    return true;
}
bool load(const std::wstring& id, IASIO*& driver, std::string& error)
{
    CLSID clsid{};
    if (id.size() != 38 || FAILED(CLSIDFromString(id.c_str(), &clsid)))
    { error = "ASIO driver ID must be an exact registered CLSID."; return false; }
#if defined(AURA_ASIO_NATIVE_FIXTURE)
    if (!test::createAsioDriver(id, driver, error)) return false;
#else
    // Only registered ASIO providers, never arbitrary COM classes from a config.
    const auto registry = AsioOutput::enumerate(error);
    if (std::none_of(registry.begin(), registry.end(), [&](const auto& d) { return _wcsicmp(d.id.c_str(), id.c_str()) == 0; }))
    { error = "Selected ASIO driver is not registered for this process architecture."; return false; }
    const auto hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid, reinterpret_cast<void**>(&driver));
    if (FAILED(hr) || !driver) { error = "Cannot open selected ASIO driver (COM " + std::to_string(hr) + ")."; return false; }
#endif
    if (!driver->init(GetDesktopWindow()))
    {
        char message[124]{}; driver->getErrorMessage(message); message[123] = 0;
        error = std::string("ASIO driver initialization failed: ") + message;
        driver->Release(); driver = nullptr; return false;
    }
    return true;
}
bool describe(IASIO& driver, AsioOutputInfo& info, std::string& error, bool includeInputs = false)
{
    info = {};
    char name[32]{}; driver.getDriverName(name); name[31] = 0; info.driverName = name;
    long inputs{}, outputs{}, min{}, max{}, preferred{}, granularity{};
    double rate{};
    if (driver.getChannels(&inputs, &outputs) != ASE_OK || outputs < 2 || outputs > 4096
        || driver.getBufferSize(&min, &max, &preferred, &granularity) != ASE_OK
        || min <= 0 || max < min || preferred < min || preferred > max || granularity < -1
        || driver.getSampleRate(&rate) != ASE_OK || !std::isfinite(rate) || rate <= 0)
    { error = "ASIO driver returned invalid output channels, buffer limits or current rate."; return false; }
    if (includeInputs && (inputs < 0 || inputs > 4096))
    { error = "ASIO driver returned invalid input channel count."; return false; }
    info.minFrames = uint32_t(min); info.maxFrames = uint32_t(max);
    info.preferredFrames = uint32_t(preferred); info.granularity = int32_t(granularity); info.currentRate = rate;
    for (const auto nominal : audioSampleRates)
        if (driver.canSampleRate(double(nominal)) == ASE_OK) info.supportedRates.push_back(nominal);
    long inputLatency{}, outputLatency{};
    if (driver.getLatencies(&inputLatency, &outputLatency) == ASE_OK)
    {
        if (outputLatency >= 0) { info.outputLatencyFrames = uint32_t(outputLatency); info.outputLatencyKnown = true; }
        if (includeInputs && inputLatency >= 0) { info.inputLatencyFrames = uint32_t(inputLatency); info.inputLatencyKnown = true; }
    }
    for (long i = 0; i < outputs; ++i)
    {
        ASIOChannelInfo native{}; native.channel = i; native.isInput = ASIOFalse;
        if (driver.getChannelInfo(&native) != ASE_OK) { error = "Cannot query ASIO output channel."; return false; }
        if (includeInputs && (native.channel != i || native.isInput != ASIOFalse))
        { error = "ASIO output descriptor changed during duplex inquiry."; return false; }
        native.name[31] = 0;
        AsioSampleCodec::Format format;
        sampleFormat(native.type, format);
        info.channels.push_back({uint32_t(i), format.containerBits, format.validBits, format.floating, native.name, int32_t(native.type)});
    }
    if (includeInputs) for (long i = 0; i < inputs; ++i)
    {
        ASIOChannelInfo native{}; native.channel = i; native.isInput = ASIOTrue;
        if (driver.getChannelInfo(&native) != ASE_OK || native.channel != i || native.isInput != ASIOTrue)
        { error = "Cannot query the selected ASIO input channels."; return false; }
        native.name[31] = 0; AsioSampleCodec::Format format; sampleFormat(native.type,format);
        info.inputChannels.push_back({uint32_t(i), format.containerBits, format.validBits, format.floating, native.name, int32_t(native.type)});
    }
    return true;
}
bool supportedBuffer(const AsioOutputInfo& info, uint32_t n)
{
    if (!n || n > 8192 || n < info.minFrames || n > info.maxFrames) return false;
    if (info.granularity == -1) return (n & (n - 1)) == 0;
    if (info.granularity == 0) return n == info.preferredFrames;
    return (n - info.minFrames) % uint32_t(info.granularity) == 0;
}
}
std::vector<AsioDriverInfo> AsioOutput::enumerate(std::string& error)
{
    error.clear(); std::vector<AsioDriverInfo> result;
    HKEY key{};
    const auto status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ | KEY_WOW64_64KEY, &key);
    if (status == ERROR_FILE_NOT_FOUND) return result;
    if (status != ERROR_SUCCESS) { error = "Cannot read ASIO driver registry."; return result; }
    for (DWORD index = 0;; ++index)
    {
        wchar_t name[256]{}; DWORD length = 256;
        const auto next = RegEnumKeyExW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (next == ERROR_NO_MORE_ITEMS) break;
        if (next != ERROR_SUCCESS) continue;
        HKEY child{};
        if (RegOpenKeyExW(key, name, 0, KEY_READ, &child) != ERROR_SUCCESS) continue;
        wchar_t id[80]{}; DWORD bytes = sizeof(id), type{};
        const auto read = RegQueryValueExW(child, L"CLSID", nullptr, &type, reinterpret_cast<BYTE*>(id), &bytes);
        RegCloseKey(child);
        if (read != ERROR_SUCCESS || type != REG_SZ || bytes < 2 || bytes > sizeof(id)) continue;
        id[79] = 0; CLSID clsid{};
        if (wcslen(id) != 38 || FAILED(CLSIDFromString(id, &clsid))) continue;
        result.push_back({id, std::wstring(name, length)});
    }
    RegCloseKey(key);
    return result;
}
bool AsioOutput::probe(const std::wstring& id, AsioOutputInfo& info, std::string& error)
{ return probeSelected(id,info,error,false); }
bool AsioOutput::probeWithInputs(const std::wstring& id, AsioOutputInfo& info, std::string& error)
{ return probeSelected(id,info,error,true); }
bool AsioOutput::probeSelected(const std::wstring& id, AsioOutputInfo& info, std::string& error, bool includeInputs)
{
    error.clear(); info = {}; ProviderOwnership ownership;
    if (!ownership.acquire()) { error = "This process already owns an ASIO driver."; return false; }
    Com com; IASIO* driver{};
    if (!com.valid()) { error = "ASIO COM apartment initialization failed."; return false; }
    if (!load(id, driver, error)) return false;
    const auto okay = describe(*driver, info, error, includeInputs);
    driver->Release(); return okay;
}
struct AsioOutput::State
{
    inline static std::atomic<State*> active{nullptr};
    ProviderOwnership ownership; // Released after driver/COM teardown, even on failed open.
    Com com;
    IASIO* driver = nullptr;
    HANDLE fault = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Config config;
    AsioOutputInfo description;
    AsioSampleCodec codec;
    AsioSampleCodec inputCodec;
    std::array<ASIOBufferInfo, 4> buffers{}; // Output pair first; optional input pair last.
    uint32_t bufferCount = 2, inputBytesPerSample = 0;
    std::array<std::vector<float>, 2> pcm;
    std::array<std::vector<std::byte>, 2> inputSnapshot;
    std::array<std::vector<float>, 2> inputPcm;
    Render render = nullptr; Submitted submitted = nullptr; Input input = nullptr; void* context = nullptr;
    bool firstInput = true;
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
    int32_t inputNativeType = -1, outputNativeType = -1;
#endif
    std::atomic<int32_t> error{0};
    enum : uint32_t { access = 1, run = 2, busy = 4, deferred = 8, ready = 16,
        faulted = 32, ownerWaiting = 64, workerLost = 128 };
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    std::atomic<uint32_t> gate{0};
    // The gate owns this single descriptor, PCM, codec and Render/Submitted pair.
    long pendingIndex = 0;
    HANDLE work = nullptr, quit = nullptr, prepared = nullptr, idle = nullptr;
    std::thread worker;
    std::atomic<DWORD> deferredError{ERROR_NOT_READY};
#if defined(AURA_ASIO_NATIVE_FIXTURE)
    test::AsioDeferredHooks hooks;
#endif
    std::atomic<uint64_t> clips{0}, failures{0};
    bool created = false, started = false, readySupported = false;
    uint32_t bytesPerSample = 0;
    static DWORD lastError() noexcept
    { const auto code = GetLastError(); return code ? code : ERROR_GEN_FAILURE; }
    // Owner-only cold waits continue pumping any windows created by the driver.
    static DWORD ownerWait(const HANDLE* handles, DWORD count, DWORD timeout = INFINITE) noexcept
    {
        const auto result = MsgWaitForMultipleObjects(count, handles, FALSE, timeout, QS_ALLINPUT);
        if (result == WAIT_OBJECT_0 + count)
        {
            MSG message{};
            for (unsigned remaining = 64; remaining && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); --remaining)
            { TranslateMessage(&message); DispatchMessageW(&message); }
        }
        return result;
    }
    bool mayRender() const noexcept
    { return (gate.load(std::memory_order_acquire) & (access | run | faulted)) == (access | run); }
    void fail(int32_t code) noexcept
    {
        gate.fetch_or(faulted, std::memory_order_acq_rel);
        int32_t expected = 0; error.compare_exchange_strong(expected, code);
        if (fault) SetEvent(fault);
    }
    void notifyIdle(uint32_t previous) noexcept
    {
        // No extra kernel event calls on the ordinary direct callback path.
        if ((previous & ownerWaiting) && idle && !SetEvent(idle)) fail(HRESULT_FROM_WIN32(lastError()));
    }
    void releaseLease() noexcept
    {
        // Signal before the final State access: owner polling may observe idle
        // immediately after BUSY clears. If the waiter arrives after this load,
        // its cold condition recheck still observes completion without a wake.
        notifyIdle(gate.load(std::memory_order_acquire));
#if defined(AURA_ASIO_NATIVE_FIXTURE)
        const auto released = hooks.leaseReleased; // Fixture-owned, not State-owned.
#endif
        gate.fetch_and(~uint32_t(busy | deferred | ready), std::memory_order_release);
#if defined(AURA_ASIO_NATIVE_FIXTURE)
        if (released) SetEvent(released);
#endif
    }
    bool takeReady() noexcept
    { return (gate.fetch_and(~uint32_t(ready), std::memory_order_acq_rel) & ready) != 0; }
    void cancelReady() noexcept
    {
        // Exactly one of producer/worker can remove READY and own cancellation.
        if (takeReady()) releaseLease();
    }
    void silence(long index) noexcept
    {
        if (index != 0 && index != 1) return;
        for (size_t ch = 0; ch < 2; ++ch) if (buffers[ch].buffers[index])
            std::memset(buffers[ch].buffers[index], 0, size_t(config.frames) * bytesPerSample);
    }
    bool snapshotInput(long index) noexcept
    {
        const auto bytes = size_t(config.frames) * inputBytesPerSample;
        if (!buffers[2].buffers[index] || !buffers[3].buffers[index]) return false;
        for (size_t ch = 0; ch < 2; ++ch)
            std::memcpy(inputSnapshot[ch].data(),buffers[ch+2].buffers[index],bytes);
        return true;
    }
    void processOwned(long index) noexcept
    {
        if (!mayRender()) { silence(index); return; }
        float* output[2]{pcm[0].data(), pcm[1].data()};
        void* native[2]{buffers[0].buffers[index], buffers[1].buffers[index]};
        const float* rendered[2]{output[0], output[1]};
        bool okay = true;
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
        const bool discarded = firstInput && config.discardInitialInput;
        bool decodeOkay = false, inputAccepted = false, renderOkay = false, encodeOkay = false;
#endif
        if (config.captureInput)
        {
            const void* raw[2]{inputSnapshot[0].data(),inputSnapshot[1].data()};
            float* captured[2]{inputPcm[0].data(),inputPcm[1].data()};
            if (firstInput && config.discardInitialInput)
                for (size_t ch=0;ch<2;++ch) std::fill_n(captured[ch],config.frames,0.f);
            else okay = inputCodec.decode(raw,captured,config.frames);
#if defined(AURA_ASIO_INPUT_ISOLATION_PROBE)
            const float* observed[2]{captured[0],captured[1]};
            test::observeAsioInput(context,raw,observed,config.frames,index,
                                   firstInput && config.discardInitialInput,okay,uint32_t(inputCodec.lastError()));
#endif
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
            decodeOkay = okay;
#endif
            firstInput = false;
            if (!okay) fail(E_FAIL);
            const float* capturedReadOnly[2]{captured[0],captured[1]};
            if (okay && mayRender()) { okay = input(context,capturedReadOnly,config.frames); if (!okay) fail(E_FAIL); }
            else okay = false;
        }
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
        inputAccepted = config.captureInput && okay;
#endif
        if (okay && mayRender()) { okay = render(context, output, config.frames); if (!okay) fail(E_FAIL); }
        else okay = false;
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
        renderOkay = okay && mayRender();
#endif
        uint32_t programmeFrames = 0;
        if (okay && mayRender())
        { okay = codec.encode(rendered, native, config.frames, &programmeFrames); if (!okay) fail(E_FAIL); }
        else okay = false;
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
        encodeOkay = okay && mayRender();
        if (config.captureInput)
        {
            const void* raw[2]{inputSnapshot[0].data(),inputSnapshot[1].data()};
            const float* decoded[2]{inputPcm[0].data(),inputPcm[1].data()};
            const void* encoded[2]{native[0],native[1]};
            test::observeAsioRenderedPcm(raw,decoded,rendered,encoded,config.frames,
                inputBytesPerSample,bytesPerSample,inputNativeType,outputNativeType,index,
                discarded,decodeOkay,inputAccepted,renderOkay,encodeOkay);
        }
#endif
        if (okay && mayRender())
        { if (readySupported && driver->outputReady() != ASE_OK) { okay = false; fail(E_FAIL); } }
        else okay = false;
        okay = okay && mayRender();
        const auto stats = codec.statistics(); clips.store(stats.clippedSamples);
        failures.store(stats.failedCalls + inputCodec.statistics().failedCalls);
        if (!okay) silence(index);
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
        if (config.captureInput) test::finishAsioRenderedPcm(okay);
#endif
        if (submitted) submitted(context, okay, config.frames, okay ? programmeFrames : 0);
    }
    void process(long index, ASIOBool direct) noexcept
    {
        if ((index != 0 && index != 1) || (direct != ASIOTrue && direct != ASIOFalse)) { fail(E_INVALIDARG); return; }
        auto previous = gate.load(std::memory_order_acquire);
        if (!(previous & access)) return;
        const bool dispatch = direct != ASIOTrue;
        if (dispatch && ((previous & (run | faulted)) != run)) return;
        if ((previous & busy) || !gate.compare_exchange_strong(previous,
            previous | busy | (dispatch ? deferred : 0u), std::memory_order_acquire, std::memory_order_relaxed))
        {
            if (previous & busy) fail(HRESULT_FROM_WIN32(ERROR_BUSY));
            return; // A concurrent owner close/fault must not be undone or retried.
        }
        if (dispatch) if (const auto code = deferredError.load(std::memory_order_acquire))
        { fail(HRESULT_FROM_WIN32(code)); releaseLease(); return; }
        // BUSY owns this snapshot until Input/Render/Submitted finish. Copy
        // before a deferred callback returns; our lease cannot freeze driver DMA.
        if (config.captureInput && mayRender() && !snapshotInput(index))
        {
            fail(E_POINTER); silence(index);
            if (submitted) submitted(context, false, config.frames, 0);
            releaseLease(); return;
        }
        if (!dispatch) { processOwned(index); releaseLease(); return; }
        pendingIndex = index;
        // A failed worker and a publishing producer cannot strand each other:
        // whoever removes READY is the sole cancellation/processing owner.
        const auto published = gate.fetch_or(ready, std::memory_order_acq_rel);
        if (published & workerLost) { cancelReady(); return; }
        // work starts unsignalled; only this producer signals it, exactly once
        // per job. A worker cannot consume this READY on an older healthy wake:
        // each prior signal was consumed before that prior lease was released.
        // A failed SetEvent creates no signal; worker-loss prevents a next job.
        if (!SetEvent(work)) { fail(HRESULT_FROM_WIN32(lastError())); cancelReady(); }
    }
    void workerLoop() noexcept
    {
        const HANDLE waits[]{quit, work};
        for (;;)
        {
            const auto result = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (result == WAIT_OBJECT_0) return; // Owner already quiesced the lease.
            if (result != WAIT_OBJECT_0 + 1)
            {
                const auto code = lastError();
                gate.fetch_or(workerLost | faulted, std::memory_order_acq_rel);
                fail(HRESULT_FROM_WIN32(code)); cancelReady(); return;
            }
#if defined(AURA_ASIO_NATIVE_FIXTURE)
            if (hooks.beforeConsume) SetEvent(hooks.beforeConsume);
            if (hooks.allowConsume) WaitForSingleObject(hooks.allowConsume, INFINITE);
#endif
            if (takeReady()) { processOwned(pendingIndex); releaseLease(); }
        }
    }
    void workerMain() noexcept
    {
        transport::AudioThreadPriority::Result observation;
#if defined(AURA_ASIO_NATIVE_FIXTURE)
        if (hooks.admissionError)
        {
            observation.threadId = GetCurrentThreadId();
            deferredError.store(hooks.admissionError, std::memory_order_release);
            SetEvent(prepared);
        }
        else
#endif
        {
            transport::AudioThreadPriority priority(&observation);
            deferredError.store(priority.registered() ? ERROR_SUCCESS
                : priority.registrationError() ? priority.registrationError() : ERROR_GEN_FAILURE, std::memory_order_release);
            if (!SetEvent(prepared)) deferredError.store(lastError(), std::memory_order_release);
            else if (priority.registered()) workerLoop();
        }
#if defined(AURA_ASIO_NATIVE_FIXTURE)
        if (hooks.workerExited) hooks.workerExited(context, observation.threadId, observation.registered, observation.reverted);
#endif
    }
    void prepareDeferred() noexcept
    {
#if defined(AURA_ASIO_NATIVE_FIXTURE)
        hooks = test::asioDeferredHooks(context);
#endif
        // Optional resources must not turn an unused worker into a direct-only
        // driver admission failure. Stop has a cold polling fallback without idle.
        for (auto* event : {&idle, &work, &quit, &prepared})
        {
            *event = CreateEventW(nullptr, event == &quit || event == &prepared, FALSE, nullptr);
            if (!*event) { deferredError.store(lastError(), std::memory_order_release); return; }
        }
        try { worker = std::thread([this] { workerMain(); }); }
        catch (...) { deferredError.store(ERROR_NOT_ENOUGH_MEMORY, std::memory_order_release); return; }
        const HANDLE waits[]{prepared, worker.native_handle()};
        auto result = ownerWait(waits, 2);
        while (result == WAIT_OBJECT_0 + 2) result = ownerWait(waits, 2);
        if (result != WAIT_OBJECT_0 || deferredError.load(std::memory_order_acquire))
        {
            if (result != WAIT_OBJECT_0)
                deferredError.store(result == WAIT_FAILED ? lastError() : ERROR_NOT_READY, std::memory_order_release);
            SetEvent(quit); worker.join();
        }
    }
    void closeAndQuiesce() noexcept
    {
        gate.fetch_and(~uint32_t(access | run), std::memory_order_acq_rel);
#if defined(AURA_ASIO_NATIVE_FIXTURE)
        if (hooks.ownerClosed) SetEvent(hooks.ownerClosed);
#endif
        gate.fetch_or(ownerWaiting, std::memory_order_acq_rel);
        while (gate.load(std::memory_order_acquire) & busy)
        {
            // Event completion is immediate in the normal case. A cold recheck
            // also handles absent/failed optional completion events safely;
            // this is not an audio deadline or permission to free live work.
            const auto result = ownerWait(idle ? &idle : nullptr, idle ? 1u : 0u, 10);
            if (result == WAIT_FAILED) fail(HRESULT_FROM_WIN32(lastError()));
        }
        gate.fetch_and(~uint32_t(ownerWaiting), std::memory_order_release);
    }
    static void switchBuffer(long index, ASIOBool direct) noexcept
    { if (auto* s = active.load(std::memory_order_acquire)) s->process(index, direct); }
    static ASIOTime* switchTime(ASIOTime* time, long index, ASIOBool direct) noexcept
    {
        if (auto* s = active.load(std::memory_order_acquire))
        {
            if (time && (time->timeInfo.flags & (kSampleRateChanged | kClockSourceChanged))) s->fail(E_ABORT);
            // ASIO systemTime is nanoseconds on the driver's authority, not QPC.
            // No implicit conversion into ClockBridge's device-clock authority.
            s->process(index, direct);
        }
        return time;
    }
    static void rateChanged(ASIOSampleRate rate) noexcept
    { if (auto* s = active.load(std::memory_order_acquire)) if (rate != double(s->config.sampleRate)) s->fail(E_ABORT); }
    static long message(long selector, long value, void*, double*) noexcept
    {
        if (selector == kAsioSelectorSupported)
            return value == kAsioEngineVersion || value == kAsioResetRequest || value == kAsioBufferSizeChange
                || value == kAsioResyncRequest || value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo;
        if (selector == kAsioEngineVersion) return 2;
        if (selector == kAsioSupportsTimeInfo) return 1;
        if (selector == kAsioResetRequest || selector == kAsioBufferSizeChange || selector == kAsioResyncRequest || selector == kAsioLatenciesChanged)
        {
            if (auto* s = active.load(std::memory_order_acquire))
                if (selector != kAsioLatenciesChanged || s->mayRender()) s->fail(E_ABORT);
            return 1;
        }
        return 0;
    }
    ASIOCallbacks callbacks{switchBuffer, rateChanged, message, switchTime};
    ~State()
    {
        closeAndQuiesce();
        if (driver && started) driver->stop();
        if (worker.joinable()) { SetEvent(quit); worker.join(); }
        if (driver && created) driver->disposeBuffers();
        State* self = this; active.compare_exchange_strong(self, nullptr);
        if (driver) driver->Release();
        for (const auto event : {idle, work, quit, prepared}) if (event) CloseHandle(event);
        if (fault) CloseHandle(fault);
    }
};
AsioOutput::AsioOutput() = default;
AsioOutput::~AsioOutput() = default;
bool AsioOutput::open(const Config& c, Render render, void* context, std::string& error, Submitted submitted, Input input)
{
    error.clear();
    if (state) { error = "ASIO output is already open."; return false; }
    openError = E_UNEXPECTED;
    auto s = std::make_unique<State>(); s->config = c; s->render = render; s->context = context; s->submitted = submitted; s->input = input;
    if (!s->com.valid() || !s->fault || !render || c.leftChannel == c.rightChannel)
    { error = "Invalid ASIO session, callback or stereo pair."; return false; }
    if (c.captureInput != (input != nullptr) || (c.captureInput && c.inputLeftChannel == c.inputRightChannel)
        || (c.discardInitialInput && !c.captureInput))
    { error = "ASIO input requires explicit opt-in, callback and distinct stereo channels."; return false; }
    if (c.captureInput && c.reopenGuard.enabled)
    { error = "Output-only ASIO recovery guard cannot authorize duplex input."; return false; }
    if (!s->ownership.acquire())
    { openError = HRESULT_FROM_WIN32(ERROR_BUSY); error = "This process already owns an ASIO driver."; return false; }
    if (!load(c.driverId, s->driver, error) || !describe(*s->driver, s->description, error,c.captureInput)) return false;
    const auto& info = s->description;
    const auto guardMatches = [&](const AsioOutputInfo& current)
    {
        if (!c.reopenGuard.enabled) return true;
        if (c.leftChannel >= current.channels.size() || c.rightChannel >= current.channels.size()) return false;
        return c.reopenGuard.matches(current.currentRate, c.sampleRate, current.minFrames,
            current.maxFrames, current.preferredFrames, current.granularity,
            current.channels[c.leftChannel].nativeType, current.channels[c.rightChannel].nativeType);
    };
    if (!guardMatches(info))
    { openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH); error = "ASIO configuration changed; guarded recovery refuses to reconfigure the driver."; return false; }
    if (!supportedBuffer(info, c.frames) || c.leftChannel >= info.channels.size() || c.rightChannel >= info.channels.size()
        || std::find(info.supportedRates.begin(), info.supportedRates.end(), c.sampleRate) == info.supportedRates.end())
    { error = "Selected ASIO channel pair, exact rate or buffer is unsupported."; return false; }
    if (c.captureInput && (c.inputLeftChannel >= info.inputChannels.size() || c.inputRightChannel >= info.inputChannels.size()))
    { error = "Selected ASIO stereo input pair is unsupported."; return false; }
    ASIOChannelInfo left{}, right{}; left.channel = long(c.leftChannel); right.channel = long(c.rightChannel);
    AsioSampleCodec::Format format;
    if (s->driver->getChannelInfo(&left) != ASE_OK || s->driver->getChannelInfo(&right) != ASE_OK
        || left.type != right.type || !sampleFormat(left.type, format))
    { error = "ASIO stereo channels require the same supported native PCM representation."; return false; }
    if (c.reopenGuard.enabled && (int32_t(left.type) != c.reopenGuard.nativeType || int32_t(right.type) != c.reopenGuard.nativeType))
    { openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH); error = "ASIO native representation changed before recovery buffer creation."; return false; }
    // Explicit format requests are not aliases for ASIO's right-justified native
    // samples. GUI uses auto/native; no WASAPI precision token is reinterpreted.
    if (c.format != OutputSampleFormat::automatic)
    { error = "ASIO uses the reported native channel format; select native/auto."; return false; }
    if (!s->codec.prepare(format, c.integerDither && !format.floating, c.frames))
    { error = "ASIO native PCM codec preparation failed."; return false; }
    s->bytesPerSample = format.containerBits / 8;
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
    s->outputNativeType = int32_t(left.type);
#endif
    s->pcm[0].resize(c.frames); s->pcm[1].resize(c.frames);
    ASIOChannelInfo inputLeft{}, inputRight{};
    if (c.captureInput)
    {
        inputLeft.channel = long(c.inputLeftChannel); inputRight.channel = long(c.inputRightChannel);
        inputLeft.isInput = inputRight.isInput = ASIOTrue;
        AsioSampleCodec::Format inputFormat;
        if (s->driver->getChannelInfo(&inputLeft) != ASE_OK || s->driver->getChannelInfo(&inputRight) != ASE_OK
            || inputLeft.channel != long(c.inputLeftChannel) || inputRight.channel != long(c.inputRightChannel)
            || inputLeft.isInput != ASIOTrue || inputRight.isInput != ASIOTrue
            || inputLeft.type != inputRight.type || !sampleFormat(inputLeft.type,inputFormat)
            || !s->inputCodec.prepare(inputFormat,false,c.frames))
        { error = "ASIO input pair requires the same supported native PCM representation."; return false; }
        s->inputBytesPerSample = inputFormat.containerBits / 8; s->bufferCount = 4;
#if defined(AURA_ASIO_RENDERED_ROUTE_PROBE)
        s->inputNativeType = int32_t(inputLeft.type);
#endif
        for (size_t ch = 0; ch < 2; ++ch)
        {
            s->inputSnapshot[ch].resize(size_t(c.frames)*s->inputBytesPerSample);
            s->inputPcm[ch].resize(c.frames);
        }
    }
    State* empty = nullptr;
    if (!State::active.compare_exchange_strong(empty, s.get())) { error = "This process already owns an ASIO driver."; return false; }
#if defined(AURA_ASIO_INPUT_ISOLATION_PROBE) || defined(AURA_ASIO_RENDERED_ROUTE_PROBE) || defined(AURA_ASIO_RETAIN_CURRENT_RATE)
    constexpr bool retainCurrentRate = true; // A diagnostic must never reconfigure hardware.
#else
    const bool retainCurrentRate = c.reopenGuard.enabled || c.retainCurrentRate;
#endif
    if (!establishAsioRate(double(c.sampleRate), retainCurrentRate, s->description.currentRate,
        [&](double& rate) { return s->driver->getSampleRate(&rate) == ASE_OK; },
        [&](double rate) { return s->driver->setSampleRate(rate) == ASE_OK; }))
    { if (c.reopenGuard.enabled) openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
      error = "ASIO sample-rate readback does not match the request."; return false; }
    if (!describe(*s->driver, s->description, error,c.captureInput) || !supportedBuffer(s->description, c.frames))
    { if (c.reopenGuard.enabled) openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
      error = "ASIO buffer limits changed at the requested rate."; return false; }
    if (!guardMatches(s->description))
    { openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH); error = "ASIO configuration changed before recovery buffer creation."; return false; }
    if (c.captureInput && (c.inputLeftChannel >= s->description.inputChannels.size()
        || c.inputRightChannel >= s->description.inputChannels.size()
        || s->description.inputChannels[c.inputLeftChannel].nativeType != inputLeft.type
        || s->description.inputChannels[c.inputRightChannel].nativeType != inputRight.type))
    { error = "ASIO input channels changed at requested rate."; return false; }
    for (size_t i = 0; i < 2; ++i) { s->buffers[i].isInput = ASIOFalse; s->buffers[i].channelNum = long(i ? c.rightChannel : c.leftChannel); }
    if (c.captureInput) for (size_t i = 0; i < 2; ++i)
    { s->buffers[i+2].isInput = ASIOTrue; s->buffers[i+2].channelNum = long(i ? c.inputRightChannel : c.inputLeftChannel); }
    if (s->driver->createBuffers(s->buffers.data(), long(s->bufferCount), long(c.frames), &s->callbacks) != ASE_OK)
    { error = "ASIO rejected the exact requested output buffers."; return false; }
    s->created = true;
    if (c.captureInput) for (size_t i = 0; i < 4; ++i)
    {
        const auto expectedChannel = i < 2 ? (i ? c.rightChannel : c.leftChannel)
            : (i == 2 ? c.inputLeftChannel : c.inputRightChannel);
        if (s->buffers[i].isInput != (i < 2 ? ASIOFalse : ASIOTrue) || s->buffers[i].channelNum != long(expectedChannel))
        { error = "ASIO duplex buffer direction or channel changed during creation."; return false; }
    }
    ASIOChannelInfo finalLeft{}, finalRight{};
    finalLeft.channel = long(c.leftChannel); finalRight.channel = long(c.rightChannel);
    if (s->driver->getChannelInfo(&finalLeft) != ASE_OK || s->driver->getChannelInfo(&finalRight) != ASE_OK
        || finalLeft.type != left.type || finalRight.type != right.type)
    { if (c.reopenGuard.enabled) openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
      error = "ASIO native channel format changed during buffer creation."; return false; }
    if (c.captureInput)
    {
        ASIOChannelInfo l{},r{}; l.channel = inputLeft.channel; r.channel = inputRight.channel; l.isInput = r.isInput = ASIOTrue;
        long inputCount{},outputCount{};
        if (s->driver->getChannelInfo(&l) != ASE_OK || s->driver->getChannelInfo(&r) != ASE_OK
            || l.channel != inputLeft.channel || r.channel != inputRight.channel || l.isInput != ASIOTrue || r.isInput != ASIOTrue
            || l.type != inputLeft.type || r.type != inputRight.type
            || s->driver->getChannels(&inputCount,&outputCount) != ASE_OK
            || inputCount != long(s->description.inputChannels.size()) || outputCount != long(s->description.channels.size()))
        { error = "ASIO input/output channels changed during buffer creation."; return false; }
    }
    if (c.reopenGuard.enabled)
    {
        AsioOutputInfo afterBuffers;
        if (!describe(*s->driver, afterBuffers, error) || !guardMatches(afterBuffers))
        { openError = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH); error = "ASIO configuration changed while creating recovery buffers."; return false; }
        s->description = std::move(afterBuffers);
    }
    else
    {
        // Buffer creation can cross a native clock change before notifications
        // are available. Never authorize the requested rate from cached info.
        double actualRate = 0;
        const auto rateResult = s->driver->getSampleRate(&actualRate);
        if (rateResult != ASE_OK || !std::isfinite(actualRate) || actualRate != double(c.sampleRate))
            s->fail(HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
        if (const auto code = s->error.load())
        {
            openError = code;
            error = code == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH)
                ? "ASIO actual sample rate changed or became unavailable during buffer creation."
                : "ASIO requested reset during preparation.";
            return false;
        }
        s->description.currentRate = actualRate;
    }
    for (size_t ch = 0; ch < s->bufferCount; ++ch) for (const auto* buffer : s->buffers[ch].buffers)
        if (!buffer) { error = "ASIO returned a null native buffer."; return false; }
    if (c.captureInput)
    {
        // Reject an input/output/half alias before the first output silence.
        std::array<std::pair<uintptr_t,size_t>,8> regions{}; size_t used = 0;
        for (size_t ch = 0; ch < 4; ++ch) for (const auto* buffer : s->buffers[ch].buffers)
        {
            const auto begin = reinterpret_cast<uintptr_t>(buffer);
            const auto bytes = size_t(c.frames)*(ch < 2 ? s->bytesPerSample : s->inputBytesPerSample);
            if (bytes > (std::numeric_limits<uintptr_t>::max)()-begin)
            { error = "ASIO native buffer address range is invalid."; return false; }
            for (size_t prior = 0; prior < used; ++prior)
                if (begin < regions[prior].first+regions[prior].second && regions[prior].first < begin+bytes)
                { error = "ASIO native duplex buffers overlap."; return false; }
            regions[used++] = {begin,bytes};
        }
    }
    s->silence(0); s->silence(1);
    s->readySupported = s->driver->outputReady() == ASE_OK;
    long inLatency{}, outLatency{};
    const auto latencyResult = s->driver->getLatencies(&inLatency, &outLatency);
    s->description.outputLatencyKnown = latencyResult == ASE_OK && outLatency >= 0;
    s->description.outputLatencyFrames = s->description.outputLatencyKnown ? uint32_t(outLatency) : 0;
    s->description.inputLatencyKnown = c.captureInput && latencyResult == ASE_OK && inLatency >= 0;
    s->description.inputLatencyFrames = s->description.inputLatencyKnown ? uint32_t(inLatency) : 0;
    if (const auto code = s->error.load()) { openError = code; error = "ASIO requested reset during preparation."; return false; }
    s->prepareDeferred();
    if (const auto code = s->error.load()) { openError = code; error = "ASIO requested reset during worker preparation."; return false; }
    state = std::move(s); return true;
}
bool AsioOutput::start(std::string& error)
{
    error.clear();
    if (!state || state->started || state->error.load()) { error = "ASIO output is not armed for start."; return false; }
    if (state->config.captureInput)
    {
        // Only the explicit new mode depends on input metadata. Revalidate at
        // Start without a rate setter; output-only recovery guards bind no input.
        AsioOutputInfo current; const auto& old = state->description; const auto& c = state->config;
        const auto sameType = [](const auto& before,const auto& after,uint32_t index)
        { return index < before.size() && index < after.size() && before[index].nativeType == after[index].nativeType; };
        const auto sameName = [&](const auto& before, const auto& after, uint32_t index)
        { return !c.retainCurrentRate || (index < before.size() && index < after.size() && before[index].name == after[index].name); };
        if (!describe(*state->driver,current,error,true) || current.currentRate != double(c.sampleRate)
            || current.channels.size() != old.channels.size() || current.inputChannels.size() != old.inputChannels.size()
            || current.minFrames != old.minFrames || current.maxFrames != old.maxFrames
            || current.preferredFrames != old.preferredFrames || current.granularity != old.granularity
            || current.inputLatencyKnown != old.inputLatencyKnown || current.inputLatencyFrames != old.inputLatencyFrames
            || current.outputLatencyKnown != old.outputLatencyKnown || current.outputLatencyFrames != old.outputLatencyFrames
            || !sameType(old.channels,current.channels,c.leftChannel) || !sameType(old.channels,current.channels,c.rightChannel)
            || !sameType(old.inputChannels,current.inputChannels,c.inputLeftChannel) || !sameType(old.inputChannels,current.inputChannels,c.inputRightChannel)
            || !sameName(old.inputChannels,current.inputChannels,c.inputLeftChannel) || !sameName(old.inputChannels,current.inputChannels,c.inputRightChannel)
            || !sameName(old.channels,current.channels,c.leftChannel) || !sameName(old.channels,current.channels,c.rightChannel))
        {
            state->fail(HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
            error = "ASIO duplex input/output configuration changed before Start."; return false;
        }
    }
    if (state->config.reopenGuard.enabled)
    {
        AsioOutputInfo current;
        const auto& config = state->config;
        if (!describe(*state->driver, current, error) || config.leftChannel >= current.channels.size()
            || config.rightChannel >= current.channels.size()
            || !config.reopenGuard.matches(current.currentRate, config.sampleRate, current.minFrames, current.maxFrames,
                current.preferredFrames, current.granularity, current.channels[config.leftChannel].nativeType,
                current.channels[config.rightChannel].nativeType)
            || current.outputLatencyKnown != state->description.outputLatencyKnown
            || current.outputLatencyFrames != state->description.outputLatencyFrames)
        {
            state->fail(HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
            error = "ASIO configuration changed before recovery Start."; return false;
        }
        if (state->error.load()) { error = "ASIO requested reset during recovery preparation."; return false; }
    }
    else
    {
        // An explicit manual start must still match its prepared DSP rate.
        // Refuse a changed clock rather than adding another rate setter.
        double actualRate = 0;
        const auto rateResult = state->driver->getSampleRate(&actualRate);
        if (rateResult != ASE_OK || !std::isfinite(actualRate) || actualRate != double(state->config.sampleRate))
            state->fail(HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
        if (const auto code = state->error.load())
        {
            error = code == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH)
                ? "ASIO actual sample rate changed or became unavailable before Start."
                : "ASIO requested reset during preparation.";
            return false;
        }
    }
    uint32_t closed = 0;
    if (!state->gate.compare_exchange_strong(closed, State::access | State::run, std::memory_order_acq_rel))
    { error = "ASIO output was closed or faulted before Start."; return false; }
    // A failed third-party start may still have partially activated callbacks.
    // Retain ownership and always attempt stop before disposing any buffers.
    state->started = true;
    state->firstInput = true;
    const auto result = state->driver->start();
    if (result != ASE_OK)
    { state->fail(int32_t(result)); state->closeAndQuiesce(); error = "ASIO start failed: " + std::to_string(result); return false; }
    if (state->error.load()) { state->closeAndQuiesce(); error = "ASIO callback rejected the stream at startup."; return false; }
    return true;
}
void AsioOutput::stop() noexcept
{
    if (!state) return;
    state->closeAndQuiesce();
    if (state->started) { const auto result = state->driver->stop(); state->started = false; if (result != ASE_OK) state->fail(int32_t(result)); }
}
HANDLE AsioOutput::faultEvent() const noexcept { return state ? state->fault : nullptr; }
int32_t AsioOutput::errorCode() const noexcept { return state ? state->error.load() : openError; }
const AsioOutputInfo& AsioOutput::info() const noexcept { static const AsioOutputInfo empty; return state ? state->description : empty; }
uint64_t AsioOutput::clippedSamples() const noexcept { return state ? state->clips.load() : 0; }
uint64_t AsioOutput::conversionFailures() const noexcept { return state ? state->failures.load() : 0; }
}
