#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "AsioRenderedPcmCapture.h"
#include "transport/AsioInputBlocks.h"
#include "transport/AsioOutput.h"
#include "transport/WasapiBackend.h"
#include "transport/WorkerProcess.h"
#include <objbase.h>
#include <iasiodrv.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace
{
using aura::WasapiBackend;
using aura::transport::WorkerProcess;
constexpr auto fixtureId = L"{6EA0A333-AB12-4CF3-9EB5-4A772AD71033}";
constexpr float guard = 12345.f;
constexpr uint32_t rate = 48000, reserve = 3;
unsigned checks = 0, failed = 0;
void check(const std::string& name, bool okay)
{
    ++checks;
    if (!okay) { ++failed; std::cerr << "FAIL: " << name << '\n'; }
}
template<class Predicate> bool await(Predicate predicate, DWORD milliseconds = 3000)
{
    const auto beginning = GetTickCount64();
    do { if (predicate()) return true; Sleep(1); } while (GetTickCount64()-beginning < milliseconds);
    return predicate();
}
uint32_t gcdOracle(uint32_t a, uint32_t b)
{
    while (b) { const auto remainder = a % b; a = b; b = remainder; }
    return a;
}
float sample(uint64_t frame, unsigned channel)
{
    const int code = int((frame*37 + channel*101) % 4093) - 2046;
    return float(code)/65536.f;
}
void packetizerCases()
{
    using aura::transport::frames;
    for (const uint32_t native : {1u,8u,64u,192u,256u,384u,480u,512u,1024u,8192u})
    {
        aura::transport::AsioInputBlocks source;
        const auto padding = frames-gcdOracle(native,frames);
        bool exact = source.prepare(native) && source.paddingFrames() == padding;
        bool observationsAbsent = true;
        std::array<std::vector<float>,2> input;
        for (auto& channel : input) channel.resize(native);
        std::array<std::array<float,frames>,2> output{};
        const float* in[]{input[0].data(),input[1].data()};
        float* out[]{output[0].data(),output[1].data()};
        uint64_t accepted = 0, rendered = 0, quantumCount = 0, callbacks = 0;
        const uint64_t cycle = frames/gcdOracle(native,frames), minimumCallbacks = 2*cycle+3;
        // Continue with legitimate fixed-size source data until the final carry
        // is zero. This verifies the tail without a synthetic flush or padding.
        for (uint64_t k = 1; k <= minimumCallbacks+cycle; ++k)
        {
            for (unsigned channel = 0; channel < 2; ++channel) for (uint32_t n = 0; n < native; ++n)
                input[channel][n] = sample(accepted+n,channel);
            exact &= source.accept(in,native); accepted += native; callbacks = k;
            const uint64_t requested = (k*native+frames-1)/frames;
            while (quantumCount < requested)
            {
                aura::ClockBridge::SourceObservation observation;
                observation.called = observation.headAcquired = observation.sourceBacked = true;
                observation.correctionPpmAfter = 17;
                exact &= source.render(out,frames,&observation);
                observationsAbsent &= !observation.called && !observation.headAcquired && !observation.sourceBacked
                    && !observation.syntheticRecovery && observation.requestedFrames == 0
                    && observation.correctionPpmAfter == 0 && observation.sourceCallBeginQpc == 0;
                for (unsigned channel = 0; channel < 2; ++channel) for (uint32_t n = 0; n < frames; ++n)
                {
                    const auto position = rendered+n;
                    const float expected = position < padding ? 0.f : sample(position-padding,channel);
                    exact &= output[channel][n] == expected;
                }
                rendered += frames; ++quantumCount;
            }
            const uint64_t carry = padding+accepted-rendered;
            exact &= carry <= padding && source.diagnostics().status == aura::ClockBridge::Status::running;
            if (k >= minimumCallbacks && carry == 0) break;
        }
        check("packetizer exact prefix identity wrap and preserved tail N"+std::to_string(native), exact
            && callbacks >= minimumCallbacks && rendered == padding+accepted);
        check("packetizer never invents independent-clock observations N"+std::to_string(native), observationsAbsent);
    }
    aura::transport::AsioInputBlocks invalid;
    check("packetizer refuses zero and over-capacity native geometry", !invalid.prepare(0) && !invalid.prepare(8193));
}
struct Event
{
    HANDLE value = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    ~Event() { if (value) CloseHandle(value); }
    void set() const { if (value) SetEvent(value); }
    bool signaled() const { return value && WaitForSingleObject(value,0) == WAIT_OBJECT_0; }
};
struct Fixture
{
    explicit Fixture(uint32_t n) : nativeFrames(n) { order.reserve(6); }
    const uint32_t nativeFrames;
    DWORD owner = 0;
    std::atomic<bool> ownerOkay{true};
    std::atomic<unsigned> factories{0}, initialized{0}, creates{0}, starts{0}, stops{0}, disposes{0}, releases{0}, setters{0}, readyCalls{0};
    ASIOCallbacks callbacks{}; // Published once before the started event; never overwritten.
    std::array<std::array<std::vector<float>,2>,4> buffers;
    std::vector<unsigned> order; // Native owner only; inspected after backend join.
    Event started;
    bool failReady=false; // Synthetic provider invalidates output only after the observer copy.
    ASIOSampleType outputType = ASIOSTFloat32LSB;
    void cold() { if (GetCurrentThreadId() != owner) ownerOkay = false; }
    void note(unsigned stage) { cold(); order.push_back(stage); }
    void fill(size_t half, uint64_t origin, bool malformed = false)
    {
        for (unsigned channel = 0; channel < 2; ++channel) for (uint32_t n = 0; n < nativeFrames; ++n)
            buffers[channel+2][half][n+1] = sample(origin+n,channel);
        if (malformed) buffers[3][half][nativeFrames] = std::numeric_limits<float>::quiet_NaN();
    }
    bool outputZero(size_t half) const
    {
        for (unsigned channel = 0; channel < 2; ++channel)
            if (!std::all_of(buffers[channel][half].begin()+1,buffers[channel][half].end()-1,[](float value) { return value == 0; })) return false;
        return true;
    }
    bool canaries() const
    {
        for (const auto& channel : buffers) for (const auto& half : channel)
            if (half.size() != nativeFrames+2 || half.front() != guard || half.back() != guard) return false;
        return true;
    }
    using InputImage = std::array<std::array<std::vector<float>,2>,2>;
    InputImage inputImage() const { return {buffers[2],buffers[3]}; }
    bool inputUnchanged(const InputImage& image) const
    {
        for (unsigned channel = 0; channel < 2; ++channel) for (unsigned half = 0; half < 2; ++half)
        {
            const auto& actual = buffers[channel+2][half]; const auto& expected = image[channel][half];
            if (actual.size() != expected.size() || std::memcmp(actual.data(),expected.data(),actual.size()*sizeof(float))) return false;
        }
        return true; // Bitwise comparison deliberately includes the first NaN.
    }
};
std::atomic<Fixture*> selected{nullptr};
class Driver final : public IASIO
{
public:
    explicit Driver(Fixture& state) : s(state) { s.owner = GetCurrentThreadId(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID,void** result) override
    { if (!result) return E_POINTER; *result = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        s.cold(); const auto remaining = --references;
        if (!remaining) { ++s.releases; s.note(6); delete this; }
        return remaining;
    }
    ASIOBool init(void*) override { ++s.initialized; s.note(1); return ASIOTrue; }
    void getDriverName(char* name) override { s.cold(); strcpy_s(name,32,"AURA duplex backend fixture"); }
    long getDriverVersion() override { s.cold(); return 1; }
    void getErrorMessage(char* text) override { strcpy_s(text,124,"Controlled IASIO only"); }
    ASIOError start() override { ++s.starts; s.note(3); s.started.set(); return ASE_OK; }
    ASIOError stop() override { ++s.stops; s.note(4); return ASE_OK; }
    ASIOError getChannels(long* input,long* output) override { s.cold(); *input = 4; *output = 2; return ASE_OK; }
    ASIOError getLatencies(long* input,long* output) override { s.cold(); *input = 37; *output = 53; return ASE_OK; }
    ASIOError getBufferSize(long* minimum,long* maximum,long* preferred,long* granularity) override
    { s.cold(); *minimum = 1; *maximum = 8192; *preferred = long(s.nativeFrames); *granularity = 1; return ASE_OK; }
    ASIOError canSampleRate(ASIOSampleRate requested) override { s.cold(); return requested == rate ? ASE_OK : ASE_NoClock; }
    ASIOError getSampleRate(ASIOSampleRate* result) override { s.cold(); *result = rate; return ASE_OK; }
    ASIOError setSampleRate(ASIOSampleRate) override { s.cold(); ++s.setters; return ASE_InvalidMode; }
    ASIOError getClockSources(ASIOClockSource*,long*) override { return ASE_NotPresent; }
    ASIOError setClockSource(long) override { return ASE_NotPresent; }
    ASIOError getSamplePosition(ASIOSamples*,ASIOTimeStamp*) override { return ASE_NotPresent; }
    ASIOError getChannelInfo(ASIOChannelInfo* channel) override
    {
        s.cold();
        if (!channel || (channel->isInput != ASIOTrue && channel->isInput != ASIOFalse)
            || channel->channel < 0 || channel->channel >= (channel->isInput ? 4 : 2)) return ASE_InvalidParameter;
        channel->type = channel->isInput ? ASIOSTFloat32LSB : s.outputType; channel->channelGroup = channel->isInput ? 1 : 0;
        channel->isActive = s.creates ? ASIOTrue : ASIOFalse;
        strcpy_s(channel->name,32,channel->isInput ? "Controlled input" : "Controlled output"); return ASE_OK;
    }
    ASIOError createBuffers(ASIOBufferInfo* buffers,long channels,long count,ASIOCallbacks* callbacks) override
    {
        s.cold();
        if (!buffers || !callbacks || channels != 4 || count != long(s.nativeFrames)) return ASE_InvalidParameter;
        for (unsigned channel = 0; channel < 4; ++channel)
            if (buffers[channel].isInput != (channel < 2 ? ASIOFalse : ASIOTrue)
                || buffers[channel].channelNum != long(channel)) return ASE_InvalidParameter;
        ++s.creates; s.note(2); s.callbacks = *callbacks;
        for (unsigned channel = 0; channel < 4; ++channel) for (unsigned half = 0; half < 2; ++half)
        {
            auto& data = s.buffers[channel][half]; data.assign(s.nativeFrames+2,guard);
            if (channel >= 2) std::fill(data.begin()+1,data.end()-1,std::numeric_limits<float>::quiet_NaN());
            buffers[channel].buffers[half] = data.data()+1;
        }
        return ASE_OK;
    }
    ASIOError disposeBuffers() override { ++s.disposes; s.note(5); return ASE_OK; }
    ASIOError controlPanel() override { return ASE_NotPresent; }
    ASIOError future(long,void*) override { return ASE_NotPresent; }
    ASIOError outputReady() override
    {
        ++s.readyCalls;
        if (!s.failReady) return ASE_OK;
        for (unsigned ch=0;ch<2;++ch) for (unsigned half=0;half<2;++half)
            std::fill(s.buffers[ch][half].begin()+1,s.buffers[ch][half].end()-1,99.f);
        return ASE_HWMalfunction;
    }
private:
    Fixture& s; ULONG references = 1;
};
WasapiBackend::Config configuration(uint32_t nativeFrames)
{
    WasapiBackend::Config config;
    config.outputBackend = WasapiBackend::OutputBackend::asio; config.asioDriverId = fixtureId;
    config.asioCaptureInput = true; config.asioInputLeftChannel = 2; config.asioInputRightChannel = 3;
    config.outputRate = rate; config.outputPeriodFrames = nativeFrames; config.workerQuanta = reserve;
    config.targetInputFrames = 0; config.loopbackKeepAlive = false; // No independent-clock prefill is relevant.
    return config;
}
struct WorkerFact
{
    uint32_t frames = 0, padding = 0, preparedLatency = 0;
    bool attempted = false, launched = false, workerReady = false, backendStarted = false, firstDiscardConfirmed = false, stopResult = false;
    uint64_t discardedNativeFrames = 0, acceptedNativeFrames = 0, submittedDspFrames = 0;
    double worstError = 0;
    int32_t captureError = 0, renderError = 0;
    WorkerProcess::Snapshot terminal;
};
struct Run
{
    Run(uint32_t frames,WorkerFact& receipt) : fixture(frames),fact(receipt)
    { fact.attempted = true; fact.frames = frames; selected.store(&fixture,std::memory_order_release); }
    ~Run() { close(); }
    void close()
    {
        if (closed) return;
        backend.stop(); // Callback context and mappings must be quiescent first.
        fact.stopResult = worker.stop(3000); fact.terminal = worker.snapshot();
        selected.store(nullptr,std::memory_order_release); closed = true;
    }
    Fixture fixture;
    WorkerProcess worker;
    WasapiBackend backend;
    WorkerFact& fact;
    bool closed = false;
};
void overloadWarningCase(const std::filesystem::path& executable, const std::filesystem::path& session)
{
    constexpr uint32_t blockFrames = 512;
    WorkerFact fact;
    Run run(blockFrames, fact);
    run.fixture.outputType = ASIOSTInt32LSB;
    const bool ready = run.worker.launch(executable.wstring(), session.wstring(), WorkerProcess::Kind::graph, 10000, {}, rate)
        && await([&] { return run.worker.poll().phase != WorkerProcess::Phase::starting; }, 10000)
        && run.worker.snapshot().phase == WorkerProcess::Phase::ready && run.worker.channel();
    const bool started = ready && run.backend.start(configuration(blockFrames), *run.worker.channel(), run.worker.inputReadyEvent())
        && await([&] { return run.fixture.started.signaled() && run.backend.diagnostics().renderStarted; });
    check("overload check opens the integer-output memory fixture and actual graph worker", started);
    if (!started) return;

    const auto switchBuffer = run.fixture.callbacks.bufferSwitch;
    switchBuffer(0, ASIOTrue); // The native first-input discard is retained.
    size_t nextHalf = 1;
    const auto emit = [&](float input)
    {
        for (int channel : {2, 3})
        {
            auto& buffer = run.fixture.buffers[size_t(channel)][nextHalf];
            std::fill(buffer.begin()+1, buffer.end()-1, input);
        }
        switchBuffer(long(nextHalf), ASIOTrue);
        nextHalf = 1 - nextHalf;
        Sleep(12);
    };
    const auto playUntil = [&](float input, auto done, uint64_t timeout)
    {
        const auto deadline = GetTickCount64() + timeout;
        do
        {
            emit(input);
            const auto status = run.backend.diagnostics();
            if (FAILED(status.captureError) || FAILED(status.renderError)) return false;
            if (done(status)) return true;
        } while (GetTickCount64() < deadline);
        return false;
    };
    const auto warns = [](const auto& status)
    { return status.renderRecentClipping && status.renderRecentEstimatedOverload && status.outputClippedSamples > 0; };
    const bool alerted = playUntil(4.f, warns, 1500);
    check("actual DSP output and integer encoding raise their two recent overload flags", alerted);
    const bool recovered = alerted && playUntil(.125f, [](const auto& status)
    { return !status.renderRecentClipping && !status.renderRecentEstimatedOverload; }, 4200);
    const auto held = run.backend.diagnostics();
    check("quiet PCM clears recent alerts while keeping the actual clipping and peak history",
        recovered && held.outputClippedSamples > 0 && held.renderEstimatedPeak > 1.9 && held.renderStarted);
    const bool returned = recovered && playUntil(2.8f, warns, 1500);
    const auto after = run.backend.diagnostics();
    check("smaller repeated overload restores both alerts without raising the lifetime peak",
        returned && after.outputClippedSamples > held.outputClippedSamples
        && after.renderEstimatedPeak == held.renderEstimatedPeak && run.fixture.canaries());
    run.close();
    check("overload fixture releases its isolated graph worker", fact.terminal.cleanupComplete
        && !fact.terminal.forced && fact.terminal.retainedProcessesExited);
}
void collectorBoundaryCases()
{
    using aura::test::AsioRenderedPcmCapture;
    AsioRenderedPcmCapture unsupported(44100,512,1,18,18);
    check("diagnostic rejects unsupported geometry before binding",!unsupported.available() && !unsupported.bind());
    AsioRenderedPcmCapture trace(rate,8192,1,19,19), collision(rate,512,1,19,19);
    const bool bound=trace.bind();
    check("diagnostic geometry is pending before the first callback",!trace.nativeGeometryObserved() && !trace.nativeGeometryMatches());
    check("only one cold-owned diagnostic binding can exist",bound && !collision.bind());
    if (!bound) return;
    check("export refuses a still-bound callback recorder",trace.exportFiles({})==ERROR_BUSY);
    std::vector<float> plane(8192,.125f);
    const float* pcm[2]{plane.data(),plane.data()}; const void* raw[2]{plane.data(),plane.data()};
    const auto limit=trace.capacityBlocks();
    for (size_t i=0;i<=limit;++i)
    {
        aura::test::observeAsioRenderedPcm(raw,pcm,pcm,raw,8192,4,4,19,19,long(i%2),false,true,true,true,true);
        aura::test::finishAsioRenderedPcm(true);
    }
    trace.unbind();
    check("capacity exhaustion retains fixed prefix and explicit lost-block denominator",trace.overflowed()
        && trace.blocks().size()==limit && trace.observedBlocks()==limit+1 && trace.finishedBlocks()==limit+1
        && !trace.pairingFailed());
    check("retained prefix is not overwritten when later callbacks overflow",trace.blocks().front().ordinal==0
        && trace.blocks().back().ordinal==limit-1 && trace.decodedInput(0).front()==.125f);
    check("first callback publishes matched geometry independently of retained sample arrays",trace.nativeGeometryObserved() && trace.nativeGeometryMatches());
    AsioRenderedPcmCapture malformed(rate,512,1,19,19);
    const bool malformedBound=malformed.bind();
    check("new diagnostic can bind after original owner unbinds",malformedBound);
    if (malformedBound)
    {
        aura::test::finishAsioRenderedPcm(false); // A receipt without a before hook is never paired evidence.
        aura::test::observeAsioRenderedPcm(raw,pcm,pcm,raw,511,4,4,19,19,0,false,true,true,true,true);
        aura::test::finishAsioRenderedPcm(true);
        malformed.unbind();
        check("missing before hook and mismatched native shape remain explicit failures",malformed.pairingFailed()
            && malformed.geometryFailed() && !malformed.blocks()[0].geometryOkay && !malformed.blocks()[0].rawCopied);
        check("first invalid callback geometry cannot publish a ready match",malformed.nativeGeometryObserved() && !malformed.nativeGeometryMatches());
    }
}
void admissionCases(WorkerProcess& worker,Fixture& fixture)
{
    for (unsigned reason = 0; reason < 3; ++reason)
    {
        auto config = configuration(512);
        if (reason == 0) config.outputBackend = WasapiBackend::OutputBackend::wasapi;
        if (reason == 1) config.captureId = L"Not an ASIO input identity";
        if (reason == 2) config.asioInputRightChannel = config.asioInputLeftChannel;
        WasapiBackend rejected;
        const bool accepted = rejected.start(config,*worker.channel(),worker.inputReadyEvent()); rejected.stop();
        check("invalid duplex config refuses before controlled IASIO activation "+std::to_string(reason), !accepted && fixture.factories == 0);
    }
    auto config = configuration(8192); config.workerQuanta = aura::transport::maximumReservedQuanta;
    WasapiBackend oversized;
    const bool started = oversized.start(config,*worker.channel(),worker.inputReadyEvent());
    const bool refused = !started || await([&] { return oversized.diagnostics().renderPhase == WasapiBackend::Phase::failed; });
    oversized.stop();
    check("native8192 exceeds31 IPC quanta and rejects before IASIO activation", refused && fixture.factories == 0
        && (8192+aura::transport::frames-1)/aura::transport::frames > aura::transport::maximumReservedQuanta
        && aura::transport::acquire(worker.channel()->input.write) == 0);
}
bool clockAbsent(const WasapiBackend::Diagnostics& d)
{
    return d.clock.status == aura::ClockBridge::Status::unprepared && d.clock.capacityFrames == 0
        && d.clock.pushedFrames == 0 && d.clock.renderedFrames == 0 && d.clock.correctionPpm == 0
        && !d.source.fixedSrcActive && d.source.rawInputRate == 0 && d.source.clockInputRate == 0
        && !d.keepAliveStarted && !d.keepAliveRunning && d.keepAliveSubmittedFrames == 0;
}
void scenario(const std::filesystem::path& executable,const std::filesystem::path& session,
    const std::filesystem::path& evidence,uint32_t nativeFrames,bool lateNaN,WorkerFact& fact,bool admission,bool readyFailure=false)
{
    // Storage/binding outlives Run, whose destructor quiesces the backend.
    aura::test::AsioRenderedPcmCapture capture(rate,nativeFrames,1,19,19);
    const bool recordingBound=capture.available() && capture.bind();
    check("paired recorder prepared and uniquely bound N"+std::to_string(nativeFrames),recordingBound);
    if (!recordingBound) return;
    Run run(nativeFrames,fact); auto& fixture = run.fixture; auto& worker = run.worker; auto& backend = run.backend;
    const std::string label = "N"+std::to_string(nativeFrames)+(lateNaN ? " late-NaN" : readyFailure ? " ready-fail" : " drain");
    const auto directory = evidence/(L"duplex-"+std::to_wstring(nativeFrames)+(lateNaN ? L"-fault" : readyFailure ? L"-ready-fail" : L"-drain"));
    std::error_code error;
    const bool fresh = std::filesystem::create_directory(directory,error);
    check(label+" uses a fresh owned evidence directory", fresh && !error);
    if (!fresh || error) return;
    fact.launched = worker.launch(executable.wstring(),session.wstring(),WorkerProcess::Kind::graph,10000,
        (directory/L"worker-session.aura").wstring(),rate);
    fact.workerReady = fact.launched && await([&] { return worker.poll().phase != WorkerProcess::Phase::starting; },10000)
        && worker.snapshot().phase == WorkerProcess::Phase::ready;
    check(label+" starts an actual ready isolated graph worker with protocol6", fact.workerReady && worker.channel()
        && worker.channel()->protocol == 6 && worker.snapshot().sampleRate == rate);
    if (!fact.workerReady || !worker.channel()) return;
    fact.preparedLatency = worker.snapshot().latencyFrames;
    if (admission) admissionCases(worker,fixture);
    const auto config = configuration(nativeFrames);
    const bool armed = backend.start(config,*worker.channel(),worker.inputReadyEvent());
    fact.backendStarted = armed && await([&]
    {
        const auto d = backend.diagnostics();
        return fixture.started.signaled() && d.captureStarted && d.renderStarted
            && d.capturePhase == WasapiBackend::Phase::active && d.renderPhase == WasapiBackend::Phase::active;
    });
    check(label+" opens one controlled duplex provider without an MM capture identity", fact.backendStarted
        && fixture.factories == 1 && fixture.creates == 1 && fixture.starts == 1 && fixture.setters == 0
        && fixture.owner != GetCurrentThreadId());
    if (!fact.backendStarted) return;
    const auto callbacks = fixture.callbacks;
    const auto initial = fixture.inputImage();
    callbacks.bufferSwitch(0,ASIOTrue); // Both native input planes deliberately contain NaN.
    auto diagnostic = backend.diagnostics();
    fact.firstDiscardConfirmed = fixture.outputZero(0)
        && fixture.inputUnchanged(initial) && fixture.canaries() && diagnostic.asioAcceptedInputFrames == 0
        && diagnostic.submittedDspFrames == 0 && diagnostic.conversionFailures == 0
        && aura::transport::acquire(worker.channel()->input.write) == 0 && !FAILED(diagnostic.renderError);
    fact.discardedNativeFrames = fact.firstDiscardConfirmed ? nativeFrames : 0;
    check(label+" discards the first NaN native block without source or worker publication", fact.firstDiscardConfirmed);
    fact.padding = diagnostic.asioInputPaddingFrames;
    check(label+" reports actual native format and explicit gcd prefix with no clock/SRC", diagnostic.asioCaptureInput
        && diagnostic.asioInputPaddingFrames == aura::transport::frames-gcdOracle(nativeFrames,aura::transport::frames)
        && diagnostic.inputRate == rate && diagnostic.inputContainerBits == 32 && diagnostic.inputValidBits == 32
        && diagnostic.inputIsFloat && diagnostic.inputChannels == 2 && !diagnostic.inputExclusive
        && diagnostic.asioInputLatencyKnown && diagnostic.asioInputLatencyFrames == 37 && clockAbsent(diagnostic));
    Sleep(12); // Only the fixture caller waits; no wait occurs inside production callback/DSP.
    const uint32_t buffers = nativeFrames == 64 ? 32 : lateNaN ? 8 : nativeFrames == 384 ? 16 : 12;
    uint64_t sourceFrames = 0, outputFrames = 0;
    bool exact = true, immutable = true, healthy = true, nonUnityWitness = false;
    double worst = 0;
    std::array<float,2> lastOutput{};
    const uint64_t firstProgramme = uint64_t(reserve)*aura::transport::frames+fact.padding+fact.preparedLatency;
    for (uint32_t buffer = 0; buffer < buffers; ++buffer)
    {
        const size_t half = (buffer+1)%2;
        fixture.fill(half,sourceFrames); const auto original = fixture.inputImage();
        callbacks.bufferSwitch(long(half),ASIOTrue); // One whole native burst, never a per-quantum wait.
        immutable &= fixture.inputUnchanged(original) && fixture.canaries();
        for (unsigned channel = 0; channel < 2; ++channel) for (uint32_t n = 0; n < nativeFrames; ++n)
        {
            const auto position = outputFrames+n;
            const float unscaled = position < firstProgramme ? 0.f : sample(position-firstProgramme,channel);
            const auto fadePosition = position < firstProgramme ? uint64_t(0) : position-firstProgramme;
            constexpr uint64_t fadeFrames = 480; // Independent 10 ms oracle at the declared 48 kHz.
            const float fade = position < firstProgramme ? 0.f : fadePosition >= fadeFrames ? 1.f : float(fadePosition)/float(fadeFrames-1);
            const float expected = (unscaled*.5f)*fade;
            const float actual = fixture.buffers[channel][half][n+1];
            exact &= std::isfinite(actual);
            if (std::isfinite(actual))
            {
                const auto difference = std::abs(double(actual)-expected); worst = std::max(worst,difference);
                exact &= difference <= 2e-6;
                if (fadePosition >= fadeFrames && std::abs(unscaled) > .01f)
                    nonUnityWitness |= std::abs(actual-unscaled) > .004f && std::abs(actual-expected) <= 2e-6f;
            }
            lastOutput[channel] = actual;
        }
        sourceFrames += nativeFrames; outputFrames += nativeFrames;
        diagnostic = backend.diagnostics();
        healthy &= !FAILED(diagnostic.captureError) && !FAILED(diagnostic.renderError) && !diagnostic.deadlineMisses
            && !diagnostic.lateDropped && diagnostic.asioAcceptedInputFrames == sourceFrames && clockAbsent(diagnostic);
        Sleep(12); // Fixed synthetic pacing after the complete native callback.
        if (!healthy) break;
    }
    fact.worstError = worst;
    check(label+" actual worker preserves unequal stereo PCM with half gain padding PDC and startup fade", exact && healthy && nonUnityWitness && immutable
        && sourceFrames == uint64_t(buffers)*nativeFrames && diagnostic.submittedDspFrames > 0);
    const auto publishedBeforeStop = aura::transport::acquire(worker.channel()->input.write);
    if (readyFailure)
    {
        fixture.failReady=true;
        fixture.fill(0,sourceFrames);
        callbacks.bufferSwitch(0,ASIOTrue);
        check(label+" provider failure silences the actual buffer after pre-handoff capture",fixture.outputZero(0)
            && await([&] { return backend.diagnostics().renderPhase==WasapiBackend::Phase::failed; }));
    }
    else if (lateNaN)
    {
        fixture.fill(0,sourceFrames,true); const auto malformed = fixture.inputImage();
        callbacks.bufferSwitch(0,ASIOTrue);
        const bool faulted = await([&] { return backend.diagnostics().renderPhase == WasapiBackend::Phase::failed; });
        diagnostic = backend.diagnostics();
        check(label+" subsequent NaN is a real native decode fault rather than another discard", faulted
            && FAILED(diagnostic.renderError) && diagnostic.conversionFailures == 1 && fixture.outputZero(0)
            && diagnostic.asioAcceptedInputFrames == sourceFrames && fixture.inputUnchanged(malformed)
            && aura::transport::acquire(worker.channel()->input.write) == publishedBeforeStop);
    }
    else
    {
        backend.requestDrain(); bool ramp = true;
        for (unsigned buffer = 0; buffer < 16 && !backend.diagnostics().faultDrainCompleted; ++buffer)
        {
            const auto phase = backend.diagnostics().renderPhase;
            if (phase == WasapiBackend::Phase::failed || phase == WasapiBackend::Phase::stopped) break;
            const size_t half = buffer%2; fixture.fill(half,sourceFrames); const auto original = fixture.inputImage();
            callbacks.bufferSwitch(long(half),ASIOTrue);
            ramp &= fixture.inputUnchanged(original) && fixture.canaries();
            for (unsigned channel = 0; channel < 2; ++channel) for (uint32_t n = 0; n < nativeFrames; ++n)
            {
                const float expected = buffer == 0 && n < 64 ? lastOutput[channel]*(1.f-float(n+1)/64.f) : 0.f;
                const float actual = fixture.buffers[channel][half][n+1];
                ramp &= std::isfinite(actual) && std::abs(actual-expected) <= 2e-6f;
            }
            Sleep(12);
        }
        diagnostic = backend.diagnostics();
        check(label+" intentional drain retains one ramp without feeding or publishing more source", ramp && diagnostic.faultDrainCompleted
            && !FAILED(diagnostic.captureError) && !FAILED(diagnostic.renderError)
            && diagnostic.asioAcceptedInputFrames == sourceFrames
            && aura::transport::acquire(worker.channel()->input.write) == publishedBeforeStop);
    }
    backend.stop(); diagnostic = backend.diagnostics();
    fact.acceptedNativeFrames = diagnostic.asioAcceptedInputFrames; fact.submittedDspFrames = diagnostic.submittedDspFrames;
    fact.captureError = diagnostic.captureError; fact.renderError = diagnostic.renderError;
    const std::vector<unsigned> expectedOrder{1,2,3,4,5,6};
    check(label+" backend quiesces before original-owner native stop dispose and release", fixture.ownerOkay
        && fixture.order == expectedOrder && fixture.stops == 1 && fixture.disposes == 1 && fixture.releases == 1
        && fixture.setters == 0 && fixture.canaries() && clockAbsent(diagnostic));
    run.close(); capture.unbind();
    const auto recorded=capture.blocks();
    check(label+" paired recorder retains first discarded native block without acquired-input claim", !recorded.empty()
        && recorded[0].discarded && !recorded[0].acquiredInputValid() && recorded[0].rawCopied
        && recorded[0].decodedCopied && recorded[0].finished && recorded[0].submitted);
    bool recordedExact=recorded.size()>=size_t(buffers)+1;
    bool encodedExact=true;
    for (size_t i=1; i<=buffers && i<recorded.size(); ++i)
    {
        const auto& block=recorded[i];
        recordedExact &= block.acquiredInputValid() && block.inputAccepted && block.renderOkay
            && block.encodeOkay && block.renderedCopied && block.encodedCopied && block.finished && block.submitted
            && block.index==int32_t(i%2) && block.inputType==19 && block.outputType==19;
        for (unsigned ch=0;ch<2;++ch) for (uint32_t n=0;n<nativeFrames;++n)
        {
            const auto offset=i*nativeFrames+n;
            const auto position=(i-1)*nativeFrames+n;
            const float expectedInput=sample(position,ch);
            const float unscaled=position<firstProgramme ? 0.f : sample(position-firstProgramme,ch);
            const auto fadePosition=position<firstProgramme ? uint64_t(0) : position-firstProgramme;
            const float fade=position<firstProgramme ? 0.f : fadePosition>=480 ? 1.f : float(fadePosition)/479.f;
            recordedExact &= capture.decodedInput(ch)[offset]==expectedInput
                && std::memcmp(capture.rawInput(ch).data()+offset*sizeof(float),&expectedInput,sizeof(float))==0
                && std::abs(capture.renderedOutput(ch)[offset]-(unscaled*.5f)*fade)<=2e-6f;
            encodedExact &= std::memcmp(capture.encodedOutput(ch).data()+offset*sizeof(float),
                capture.renderedOutput(ch).data()+offset,sizeof(float))==0;
        }
    }
    check(label+" same blocks retain original input and actual nonunity DSP padded faded output",recordedExact);
    check(label+" recorded encoded float bytes equal actual rendered PCM before provider handoff",encodedExact);
    if (lateNaN)
    {
        const auto& last=recorded.back();
        check(label+" failed native decode cannot masquerade as rendered or submitted PCM",last.rawCopied && !last.decodeOkay
            && !last.acquiredInputValid() && !last.renderOkay && !last.renderedCopied && !last.encodeOkay
            && !last.encodedCopied && last.finished && !last.submitted && capture.failedSubmissions()==1);
    }
    if (readyFailure)
    {
        const auto& last=recorded.back(); bool preHandoff=true, nonzero=false;
        for (unsigned ch=0;ch<2;++ch) for (uint32_t n=0;n<nativeFrames;++n)
        {
            const auto offset=last.frameOffset+n;
            preHandoff &= std::memcmp(capture.encodedOutput(ch).data()+offset*sizeof(float),
                capture.renderedOutput(ch).data()+offset,sizeof(float))==0;
            nonzero |= std::abs(capture.renderedOutput(ch)[offset])>.0001f;
        }
        check(label+" provider-overwritten buffer cannot replace the retained pre-outputReady encoded image",preHandoff && nonzero
            && last.renderOkay && last.encodeOkay && last.encodedCopied && last.finished && !last.submitted
            && capture.failedSubmissions()==1);
    }
    check(label+" every observed block has one final receipt with no collector loss",capture.observedBlocks()==recorded.size()
        && capture.finishedBlocks()==recorded.size() && !capture.overflowed() && !capture.pairingFailed()
        && !capture.geometryFailed() && !capture.pointersFailed() && !capture.timingFailed());
    const auto traceDirectory=directory/L"paired-pcm";
    check(label+" retained export creates a new owned directory",std::filesystem::create_directory(traceDirectory));
    check(label+" paired evidence export succeeds once",capture.exportFiles(traceDirectory)==ERROR_SUCCESS);
    check(label+" export cannot overwrite evidence",capture.exportFiles(traceDirectory)!=ERROR_SUCCESS);
    check(label+" actual worker exits naturally after backend join with retained cleanup facts", fact.stopResult
        && fact.terminal.cleanupComplete && !fact.terminal.forced && fact.terminal.exitCodeValid && fact.terminal.exitCode == 0
        && fact.terminal.retainedProcessesExited && fact.terminal.jobSnapshotsComplete);
}
}
namespace aura::test
{
AsioDeferredHooks asioDeferredHooks(void*) noexcept { return {}; }
bool createAsioDriver(const std::wstring& id,IASIO*& driver,std::string& error)
{
    driver = nullptr;
    auto* fixture = selected.load(std::memory_order_acquire);
    if (!fixture || id != fixtureId) { error = "Only the unregistered controlled duplex fixture is available."; return false; }
    ++fixture->factories; driver = new Driver(*fixture); return true;
}
}
int wmain(int argc,wchar_t** argv)
{
    std::array<WorkerFact,5> workers{};
    try
    {
        const bool arguments = argc == 4;
        check("requires absolute graph-worker executable session and evidence directory", arguments);
        if (arguments)
        {
            const std::filesystem::path executable(argv[1]),session(argv[2]),evidenceRoot(argv[3]);
            const bool paths = executable.is_absolute() && session.is_absolute() && evidenceRoot.is_absolute()
                && std::filesystem::is_regular_file(executable) && std::filesystem::is_regular_file(session)
                && std::filesystem::is_directory(evidenceRoot.parent_path());
            check("worker fixture inputs exist and evidence parent is explicit", paths);
            if (paths)
            {
                std::error_code error;
                std::filesystem::create_directories(evidenceRoot,error);
                const bool rootReady = !error && std::filesystem::is_directory(evidenceRoot);
                check("evidence root is available without replacing existing artifacts", rootReady);
                if (rootReady)
                {
                    const auto evidence = evidenceRoot/(L"run-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
                    const bool fresh = std::filesystem::create_directory(evidence,error);
                    check("each invocation retains a fresh owned evidence directory", fresh && !error);
                    if (fresh && !error)
                    {
                        packetizerCases();
                        collectorBoundaryCases();
                        scenario(executable,session,evidence,512,false,workers[0],true);
                        scenario(executable,session,evidence,64,false,workers[1],false);
                        scenario(executable,session,evidence,384,false,workers[2],false);
                        scenario(executable,session,evidence,512,true,workers[3],false);
                        scenario(executable,session,evidence,512,false,workers[4],false,true);
                        overloadWarningCase(executable,session);
                    }
                }
            }
        }
    }
    catch (const std::exception& exception) { check(std::string("unexpected fixture exception: ")+exception.what(),false); }
    catch (...) { check("unexpected nonstandard fixture exception",false); }
    std::cout << std::boolalpha << std::setprecision(17) << "{\"checks\":" << checks << ",\"failed\":" << failed << ",\"workers\":[";
    for (size_t index = 0; index < workers.size(); ++index)
    {
        const auto& fact = workers[index]; const auto& terminal = fact.terminal;
        std::cout << (index ? "," : "") << "{\"frames\":" << fact.frames << ",\"attempted\":" << fact.attempted
            << ",\"launched\":" << fact.launched << ",\"workerReady\":" << fact.workerReady << ",\"backendStarted\":" << fact.backendStarted
            << ",\"paddingFrames\":" << fact.padding << ",\"preparedLatencyFrames\":" << fact.preparedLatency
            << ",\"firstDiscardConfirmed\":" << fact.firstDiscardConfirmed << ",\"discardedNativeFrames\":" << fact.discardedNativeFrames << ",\"acceptedNativeFrames\":" << fact.acceptedNativeFrames
            << ",\"submittedDspFrames\":" << fact.submittedDspFrames << ",\"worstSampleError\":" << fact.worstError
            << ",\"captureError\":" << fact.captureError << ",\"renderError\":" << fact.renderError
            << ",\"workerPid\":" << terminal.processId << ",\"workerWinError\":" << terminal.winError << ",\"stopResult\":" << fact.stopResult
            << ",\"exitCodeValid\":" << terminal.exitCodeValid << ",\"exitCode\":" << terminal.exitCode
            << ",\"forced\":" << terminal.forced << ",\"cleanupComplete\":" << terminal.cleanupComplete
            << ",\"cleanupError\":" << terminal.cleanupError << ",\"jobSnapshotsComplete\":" << terminal.jobSnapshotsComplete
            << ",\"retainedDescendants\":" << terminal.retainedDescendants << ",\"retainedProcessesExited\":" << terminal.retainedProcessesExited << '}';
    }
    std::cout << "],\"registeredDriverUsed\":false,\"hardwareStreamsStarted\":false,\"callbackPacingMilliseconds\":12,"
        "\"claimLimit\":\"Controlled IASIO and actual isolated graph worker with synthetic callback pacing; no hardware clock, system route or realtime deadline qualification.\"}\n";
    return failed ? 1 : 0;
}
