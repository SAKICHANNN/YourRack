#include "transport/AsioOutput.h"
#include <objbase.h>
#include <iasiodrv.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace
{
// The control view stores this exact three-argument function signature.
static_assert(std::is_same_v<decltype(&aura::AsioOutput::probe),
    bool (*)(const std::wstring&,aura::AsioOutputInfo&,std::string&)>);
constexpr auto fixtureId = L"{01234567-89AB-CDEF-0123-456789ABCDEF}";
enum class Change { none, rate, geometry, type, rateReadFailure, inputType, inputCount, outputCount };
struct Event
{
    HANDLE handle;
    explicit Event(bool signaled = false) : handle(CreateEventW(nullptr, TRUE, signaled, nullptr)) {}
    ~Event() { if (handle) CloseHandle(handle); }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    bool wait(DWORD timeout = 3000) const { return WaitForSingleObject(handle, timeout) == WAIT_OBJECT_0; }
    void set() const { SetEvent(handle); }
    void reset() const { ResetEvent(handle); }
};
struct Fixture
{
    double rate = 48000;
    long minimum = 64, maximum = 4096, preferred = 512, granularity = -1;
    ASIOSampleType type = ASIOSTInt32LSB24;
    long latency = 128;
    long inputCount = 0, outputCount = 2, inputLatency = 96;
    ASIOSampleType inputType = ASIOSTInt32LSB;
    long mismatchedInputChannel = -1;
    bool rejectInputQueries = false, inputOk = true, nullInputBuffer = false, aliasInputOutput = false, mutateInputDescriptor = false;
    unsigned inputQueries = 0, createdDescriptors = 0;
    uint32_t inputWidth = 0;
    std::array<long,2> createdInputChannels{};
    bool createdWithInput = false;
    bool initOk = true, resetDuringCreate = false, resetDuringStart = false, renderOk = true, nullBuffer = false;
    bool probeDuringInit = false, probeDuringRelease = false, nestedProbeRejected = false;
    bool resetDuringRateRead = false;
    ASIOError startResult = ASE_OK, rateReadResult = ASE_OK;
    Change changeDuringCreate = Change::none;
    unsigned factories = 0, init = 0, creates = 0, starts = 0, stops = 0, disposes = 0, releases = 0, setters = 0;
    std::atomic<unsigned> renders{0}, submissions{0}, consumers{0}, maxConsumers{0}, readyCalls{0}, readyActive{0};
    std::atomic<uint32_t> lastProgrammeFrames{0};
    std::atomic<unsigned> inputs{0}, inputActive{0}, callbackSteps{0}, inputStep{0}, renderStep{0}, readyStep{0}, submissionStep{0};
    std::atomic<bool> inputMatches{true}, callbackOrderOkay{true};
    std::atomic<bool> lastSubmission{false}, ownerCalls{true}, waitsOkay{true}, readyPcm{true};
    std::atomic<DWORD> renderThread{0}, submittedThread{0}, readyThread{0}, exitedThread{0};
    std::atomic<DWORD> inputThread{0};
    std::atomic<unsigned> workerExits{0};
    std::atomic<bool> registered{false}, reverted{false};
    const DWORD owner = GetCurrentThreadId();
    DWORD workerAdmissionError = 0;
    bool holdBeforeConsume = false, callbackDuringCreate = false, deferredDuringStart = false;
    bool callbackDuringStop = false, callbackDuringDispose = false, checkReadyPcm = true;
    bool hooksCaptured = false;
    ASIOError readyResult = ASE_OK;
    size_t expectedHalf = 0;
    Event renderEntered, allowRender{true}, submissionEntered, allowSubmission{true};
    Event inputEntered, allowInput{true};
    Event beforeConsume, allowConsume{true}, ownerClosed, readyEntered, allowReady{true}, leaseReleased, nativeStopEntered;
    ASIOCallbacks callbacks{};
    std::array<std::array<std::vector<std::byte>, 2>, 2> buffers;
    std::array<std::array<std::vector<std::byte>, 2>, 2> inputBuffers, inputAtCreate;
    std::array<std::array<float,512>,2> receivedInput{};
    std::vector<std::string> order;
    void controlThread() { if (GetCurrentThreadId() != owner) ownerCalls = false; }
    void change(Change change)
    {
        if (change == Change::rate) rate = 96000;
        if (change == Change::geometry) minimum = 128;
        if (change == Change::type) type = ASIOSTInt32MSB24;
        if (change == Change::rateReadFailure) rateReadResult = ASE_NoClock;
        if (change == Change::inputType) inputType = ASIOSTInt32MSB;
        if (change == Change::inputCount) inputCount += 2;
        if (change == Change::outputCount) outputCount += 2;
    }
};
uint32_t nativeWidth(ASIOSampleType type)
{
    switch (type)
    {
    case ASIOSTInt16LSB: case ASIOSTInt16MSB: return 2;
    case ASIOSTInt24LSB: case ASIOSTInt24MSB: return 3;
    case ASIOSTFloat64LSB: case ASIOSTFloat64MSB: return 8;
    case ASIOSTInt32LSB: case ASIOSTInt32MSB: case ASIOSTFloat32LSB: case ASIOSTFloat32MSB:
    case ASIOSTInt32LSB16: case ASIOSTInt32MSB16: case ASIOSTInt32LSB18: case ASIOSTInt32MSB18:
    case ASIOSTInt32LSB20: case ASIOSTInt32MSB20: case ASIOSTInt32LSB24: case ASIOSTInt32MSB24: return 4;
    default: return 0;
    }
}
void writeNativeWord(std::byte* destination, uint64_t word, uint32_t width, bool bigEndian = false)
{
    for (uint32_t n = 0; n < width; ++n)
        destination[bigEndian ? width-1-n : n] = std::byte((word >> (8*n)) & 255);
}
float inputValue(size_t channel, size_t frame, size_t half, unsigned variant = 0)
{
    constexpr std::array<std::array<float,4>,2> values{{{{.125f,-.25f,.375f,-.5f}},{{-.625f,.75f,-.875f,.0625f}}}};
    return values[channel][(frame + half) % 4] * (variant ? -.5f : 1.f);
}
void fillNativeInput(Fixture& s, size_t half, unsigned variant = 0)
{
    for (size_t channel = 0; channel < 2; ++channel) for (size_t frame = 0; frame < 512; ++frame)
    {
        const auto value = inputValue(channel,frame,half,variant);
        uint64_t word = 0;
        if (s.inputType == ASIOSTFloat32LSB || s.inputType == ASIOSTFloat32MSB)
            word = std::bit_cast<uint32_t>(value);
        else if (s.inputType == ASIOSTFloat64LSB || s.inputType == ASIOSTFloat64MSB)
            word = std::bit_cast<uint64_t>(double(value));
        else
        {
            unsigned valid = s.inputWidth * 8;
            if (s.inputType == ASIOSTInt32LSB16 || s.inputType == ASIOSTInt32MSB16) valid = 16;
            if (s.inputType == ASIOSTInt32LSB18 || s.inputType == ASIOSTInt32MSB18) valid = 18;
            if (s.inputType == ASIOSTInt32LSB20 || s.inputType == ASIOSTInt32MSB20) valid = 20;
            if (s.inputType == ASIOSTInt32LSB24 || s.inputType == ASIOSTInt32MSB24) valid = 24;
            word = uint64_t(int64_t(std::llround(std::ldexp(double(value),int(valid)-1))));
        }
        writeNativeWord(s.inputBuffers[channel][half].data()+4+frame*s.inputWidth,word,s.inputWidth,
            s.inputType < ASIOSTInt16LSB);
    }
}
bool encoded(const Fixture&, size_t half = 0);
Fixture* selected = nullptr;
unsigned checks = 0, failures = 0;
void check(const std::string& name, bool passed)
{
    ++checks;
    if (!passed) { ++failures; std::cerr << "FAIL: " << name << '\n'; }
}
class Driver final : public IASIO
{
public:
    explicit Driver(Fixture& state) : s(state) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override
    { if (!out) return E_POINTER; *out = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        s.controlThread();
        const auto remaining = --references;
        if (!remaining)
        {
            if (s.probeDuringRelease)
            {
                s.probeDuringRelease = false;
                aura::AsioOutputInfo info; std::string error;
                s.nestedProbeRejected = !aura::AsioOutput::probe(fixtureId,info,error);
            }
            ++s.releases; s.order.emplace_back("release"); delete this;
        }
        return remaining;
    }
    ASIOBool init(void*) override
    {
        s.controlThread();
        ++s.init; s.order.emplace_back("init");
        if (s.probeDuringInit)
        {
            s.probeDuringInit = false;
            aura::AsioOutputInfo info; std::string error;
            s.nestedProbeRejected = !aura::AsioOutput::probe(fixtureId,info,error);
        }
        return s.initOk ? ASIOTrue : ASIOFalse;
    }
    void getDriverName(char* name) override { strcpy_s(name, 32, "AURA controlled native fixture"); }
    long getDriverVersion() override { return 1; }
    void getErrorMessage(char* text) override { strcpy_s(text, 124, "controlled failure"); }
    ASIOError start() override
    {
        s.controlThread();
        ++s.starts; s.order.emplace_back("start");
        if (s.resetDuringStart) s.callbacks.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
        else if (s.deferredDuringStart) s.callbacks.bufferSwitch(0, ASIOFalse);
        else if (s.startResult != ASE_OK) s.callbacks.bufferSwitch(0, ASIOTrue);
        return s.startResult;
    }
    ASIOError stop() override
    {
        s.controlThread();
        s.nativeStopEntered.set();
        if (s.consumers || s.inputActive || s.readyActive) s.ownerCalls = false;
        ++s.stops; s.order.emplace_back("stop");
        if (s.callbackDuringStop)
        { s.callbacks.bufferSwitch(0, ASIOTrue); s.callbacks.bufferSwitch(1, ASIOFalse); }
        return ASE_OK;
    }
    ASIOError getChannels(long* input, long* output) override { *input = s.inputCount; *output = s.outputCount; return ASE_OK; }
    ASIOError getLatencies(long* input, long* output) override { *input = s.inputCount ? s.inputLatency : 0; *output = s.latency; return ASE_OK; }
    ASIOError getBufferSize(long* minimum, long* maximum, long* preferred, long* granularity) override
    { *minimum = s.minimum; *maximum = s.maximum; *preferred = s.preferred; *granularity = s.granularity; return ASE_OK; }
    ASIOError canSampleRate(ASIOSampleRate rate) override
    { return rate == 44100 || rate == 48000 || rate == 96000 ? ASE_OK : ASE_NoClock; }
    ASIOError getSampleRate(ASIOSampleRate* rate) override
    {
        if (s.resetDuringRateRead && s.callbacks.asioMessage)
        {
            s.resetDuringRateRead = false;
            s.callbacks.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
        }
        if (s.rateReadResult == ASE_OK) *rate = s.rate;
        return s.rateReadResult;
    }
    ASIOError setSampleRate(ASIOSampleRate rate) override { s.controlThread(); ++s.setters; s.rate = rate; return ASE_OK; }
    ASIOError getClockSources(ASIOClockSource*, long*) override { return ASE_NotPresent; }
    ASIOError setClockSource(long) override { return ASE_NotPresent; }
    ASIOError getSamplePosition(ASIOSamples*, ASIOTimeStamp*) override { return ASE_NotPresent; }
    ASIOError getChannelInfo(ASIOChannelInfo* info) override
    {
        if (!info || (info->isInput != ASIOFalse && info->isInput != ASIOTrue)) return ASE_InvalidParameter;
        const bool input = info->isInput == ASIOTrue;
        if (input) ++s.inputQueries;
        if (info->channel < 0 || info->channel >= (input ? s.inputCount : s.outputCount)
            || (input && s.rejectInputQueries)) return ASE_InvalidParameter;
        info->type = input ? (info->channel == s.mismatchedInputChannel ? ASIOSTInt16LSB : s.inputType) : s.type;
        info->isActive = s.createdDescriptors ? ASIOTrue : ASIOFalse;
        info->channelGroup = input ? 1 : 0;
        const auto name = input ? "Input " + std::to_string(info->channel) : std::string(info->channel ? "Right" : "Left");
        strcpy_s(info->name, 32, name.c_str()); return ASE_OK;
    }
    ASIOError createBuffers(ASIOBufferInfo* buffers, long channels, long frames, ASIOCallbacks* callbacks) override
    {
        s.controlThread();
        if ((channels != 2 && channels != 4) || frames != 512 || !callbacks || !buffers
            || buffers[0].isInput != ASIOFalse || buffers[1].isInput != ASIOFalse
            || buffers[0].channelNum != 0 || buffers[1].channelNum != 1) return ASE_InvalidParameter;
        if (channels == 4 && (buffers[2].isInput != ASIOTrue || buffers[3].isInput != ASIOTrue
            || buffers[2].channelNum < 0 || buffers[2].channelNum >= s.inputCount
            || buffers[3].channelNum < 0 || buffers[3].channelNum >= s.inputCount
            || buffers[2].channelNum == buffers[3].channelNum || !nativeWidth(s.inputType))) return ASE_InvalidParameter;
        s.createdDescriptors = unsigned(channels); s.createdWithInput = channels == 4;
        ++s.creates; s.order.emplace_back("create"); s.callbacks = *callbacks;
        if (s.callbackDuringCreate)
        { s.callbacks.bufferSwitch(0, ASIOFalse); s.callbacks.bufferSwitch(1, ASIOTrue); }
        for (long c = 0; c < 2; ++c) for (long half = 0; half < 2; ++half)
        {
            auto& bytes = s.buffers[size_t(c)][size_t(half)];
            bytes.assign(size_t(frames) * 4 + 8, std::byte{0xa5}); buffers[c].buffers[half] = bytes.data() + 4;
        }
        if (s.nullBuffer) buffers[1].buffers[1] = nullptr;
        if (s.createdWithInput)
        {
            s.inputWidth = nativeWidth(s.inputType);
            for (size_t channel = 0; channel < 2; ++channel)
            {
                s.createdInputChannels[channel] = buffers[channel+2].channelNum;
                for (size_t half = 0; half < 2; ++half)
                {
                    auto& bytes = s.inputBuffers[channel][half];
                    bytes.assign(size_t(frames)*s.inputWidth+8,std::byte{0x5a});
                    buffers[channel+2].buffers[half] = bytes.data()+4;
                }
            }
            fillNativeInput(s,0); fillNativeInput(s,1); s.inputAtCreate = s.inputBuffers;
            if (s.nullInputBuffer) buffers[3].buffers[1] = nullptr;
            if (s.aliasInputOutput) buffers[2].buffers[0] = buffers[0].buffers[0];
            if (s.mutateInputDescriptor) buffers[2].isInput = ASIOFalse;
        }
        s.change(s.changeDuringCreate);
        if (s.resetDuringCreate) s.callbacks.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
        return ASE_OK;
    }
    ASIOError disposeBuffers() override
    {
        s.controlThread();
        if (s.consumers || s.inputActive || s.readyActive || (s.hooksCaptured && s.workerExits != 1)) s.ownerCalls = false;
        if (s.callbackDuringDispose)
        { s.callbacks.bufferSwitch(0, ASIOFalse); s.callbacks.bufferSwitch(1, ASIOTrue); }
        ++s.disposes; s.order.emplace_back("dispose"); s.callbacks = {}; return ASE_OK;
    }
    ASIOError controlPanel() override { return ASE_NotPresent; }
    ASIOError future(long, void*) override { return ASE_NotPresent; }
    ASIOError outputReady() override
    {
        ++s.readyCalls;
        if (s.renders)
        {
            if (s.createdWithInput) s.readyStep = ++s.callbackSteps;
            ++s.readyActive; s.readyThread = GetCurrentThreadId();
            if (s.checkReadyPcm && !encoded(s, s.expectedHalf)) s.readyPcm = false;
            s.readyEntered.set();
            if (!s.allowReady.wait(INFINITE)) s.waitsOkay = false;
            --s.readyActive;
        }
        return s.readyResult;
    }
private:
    Fixture& s;
    ULONG references = 1;
};
bool render(void* context, float* const output[2], uint32_t frames) noexcept
{
    auto& s = *static_cast<Fixture*>(context); ++s.renders;
    if (s.createdWithInput)
    {
        s.renderStep = ++s.callbackSteps;
        if (s.inputActive || !s.inputStep || s.inputs != s.renders) s.callbackOrderOkay = false;
    }
    const auto active = ++s.consumers;
    auto maximum = s.maxConsumers.load();
    while (maximum < active && !s.maxConsumers.compare_exchange_weak(maximum, active)) {}
    s.renderThread = GetCurrentThreadId(); s.renderEntered.set();
    if (!s.allowRender.wait(INFINITE)) s.waitsOkay = false;
    for (uint32_t i = 0; i < frames; ++i) { output[0][i] = .25f; output[1][i] = -.25f; }
    return s.renderOk;
}
bool input(void* context, const float* const captured[2], uint32_t frames) noexcept
{
    auto& s = *static_cast<Fixture*>(context); ++s.inputs; ++s.inputActive;
    s.inputThread = GetCurrentThreadId(); s.inputStep = ++s.callbackSteps;
    const bool valid = captured && captured[0] && captured[1] && frames == 512;
    if (!valid) s.inputMatches = false;
    else for (size_t channel = 0; channel < 2; ++channel) for (size_t frame = 0; frame < frames; ++frame)
    {
        s.receivedInput[channel][frame] = captured[channel][frame];
        if (captured[channel][frame] != inputValue(channel,frame,s.expectedHalf)) s.inputMatches = false;
    }
    s.inputEntered.set();
    if (!s.allowInput.wait(INFINITE)) s.waitsOkay = false;
    // The read-only callback view must not be overwritten by a rejected caller.
    if (valid) for (size_t channel = 0; channel < 2; ++channel) for (size_t frame = 0; frame < frames; ++frame)
        if (captured[channel][frame] != s.receivedInput[channel][frame]) s.inputMatches = false;
    --s.inputActive; return s.inputOk;
}
void submitted(void* context, bool okay, uint32_t frames, uint32_t programmeFrames) noexcept
{
    auto& s = *static_cast<Fixture*>(context);
    if (s.createdWithInput)
    {
        s.submissionStep = ++s.callbackSteps;
        if (s.inputActive) s.callbackOrderOkay = false;
    }
    s.submittedThread = GetCurrentThreadId(); s.submissionEntered.set();
    if (!s.allowSubmission.wait(INFINITE)) s.waitsOkay = false;
    s.lastProgrammeFrames = programmeFrames;
    s.lastSubmission = okay && frames == 512; ++s.submissions;
    // Preserve legacy output-only accounting. Duplex Input/decode can fail
    // before Render accepts a DSP call, while still requiring a native receipt.
    if (!s.createdWithInput || s.consumers) --s.consumers;
}
aura::AsioOutput::Config configuration(bool guarded)
{
    aura::AsioOutput::Config c; c.driverId = fixtureId;
    if (guarded) c.reopenGuard = {true, 64, 4096, 512, -1, int32_t(ASIOSTInt32LSB24)};
    return c;
}
bool cleanup(const Fixture& s, bool started, bool created)
{
    const std::vector<std::string> expected = started
        ? std::vector<std::string>{"init", "create", "start", "stop", "dispose", "release"}
        : created ? std::vector<std::string>{"init", "create", "dispose", "release"}
                  : std::vector<std::string>{"init", "release"};
    return s.order == expected && s.factories == 1 && s.init == 1 && s.releases == 1 && s.stops == unsigned(started)
        && s.creates == unsigned(created) && s.disposes == unsigned(created);
}
bool silent(const Fixture& s, size_t half)
{
    for (const auto& channel : s.buffers)
        if (channel[half].size() != 512*4+8
            || !std::all_of(channel[half].begin()+4, channel[half].end()-4, [](std::byte b) { return b == std::byte{}; })) return false;
    return true;
}
bool canaries(const Fixture& s)
{
    for (const auto& channel : s.buffers) for (const auto& half : channel)
    {
        if (half.size() != 512*4+8) return false;
        for (size_t i = 0; i < 4; ++i)
            if (half[i] != std::byte{0xa5} || half[half.size()-1-i] != std::byte{0xa5}) return false;
    }
    return true;
}
bool encoded(const Fixture& s, size_t half)
{
    // Independent literal oracle: right-justified signed24 samples in32 bits.
    const std::array<std::array<uint8_t,4>,2> words{{{0,0,0x20,0},{0,0,0xe0,0xff}}};
    for (const auto& channel : s.buffers) if (channel[half].size() != 512*4+8) return false;
    for (size_t c = 0; c < 2; ++c) for (size_t i = 0; i < s.buffers[c][half].size()-8; ++i)
        if (std::to_integer<uint8_t>(s.buffers[c][half][i+4]) != words[c][i % 4]) return false;
    return true;
}
void unchangedReopen()
{
    std::string error; Fixture first; selected = &first;
    {
        aura::AsioOutput output;
        const bool started = output.open(configuration(false),render,&first,error,submitted) && output.start(error);
        check("original manual adapter opens and starts", started);
        if (!started) return;
        check("both double buffers start silent with intact boundaries", silent(first,0) && silent(first,1) && canaries(first));
        first.callbacks.bufferSwitch(0, ASIOTrue);
        check("actual native callback encodes independent signed24 stereo words", encoded(first) && first.renders == 1 && first.lastSubmission);
        check("driver reset callback is accepted", first.callbacks.asioMessage(kAsioResetRequest,0,nullptr,nullptr) == 1);
        check("driver reset latches native E_ABORT and signals real fault event", output.errorCode() == E_ABORT && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0);
        first.callbacks.bufferSwitch(0, ASIOTrue); // Reuse the previously nonzero half.
        check("callbacks after reset overwrite signal with silence without consuming more DSP", silent(first,0) && first.renders == 1 && first.submissions == 1);
        check("native encode and fault silence stay within supplied buffers", canaries(first));
        output.stop();
    }
    check("reset owner fully stops disposes and releases once in order", cleanup(first,true,true));
    Fixture next; selected = &next;
    {
        aura::AsioOutput output;
        const bool started = output.open(configuration(true),render,&next,error,submitted) && output.start(error);
        check("guarded new owner reopens only after prior full destruction", started);
        if (!started) return;
        next.callbacks.bufferSwitch(0,ASIOTrue);
        check("guarded recovered callback produces exact native words", encoded(next) && next.lastSubmission && output.errorCode() == 0);
        output.stop(); output.stop();
    }
    check("unchanged native reconnect never calls sample-rate setter", first.setters == 0 && next.setters == 0);
    check("recovered owner stop is idempotent and releases once", cleanup(next,true,true));
}
void changedConfiguration()
{
    std::string error;
    for (const auto change : {Change::rate,Change::geometry,Change::type})
    {
        Fixture s; s.change(change); selected = &s;
        {
            aura::AsioOutput output;
            check("pre-open native change refuses before buffer creation", !output.open(configuration(true),render,&s,error) && output.errorCode() == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
        }
        check("pre-open rejection releases provider without create/start/setter", cleanup(s,false,false) && s.setters == 0 && s.starts == 0);
        Fixture during; during.changeDuringCreate = change; selected = &during;
        {
            aura::AsioOutput output;
            check("post-create native change refuses before Start", !output.open(configuration(true),render,&during,error) && output.errorCode() == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
        }
        check("post-create rejection disposes actual buffers once without setter", cleanup(during,false,true) && during.starts == 0 && during.setters == 0);
        Fixture beforeStart; selected = &beforeStart;
        {
            aura::AsioOutput output;
            check("pre-Start change fixture opens unchanged", output.open(configuration(true),render,&beforeStart,error));
            beforeStart.change(change);
            check("pre-Start native change refuses hardware Start and signals fault", !output.start(error)
                && output.errorCode() == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH) && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0);
        }
        check("pre-Start refusal disposes buffers with no start/setter", cleanup(beforeStart,false,true) && beforeStart.starts == 0 && beforeStart.setters == 0);
    }
    Fixture latency; selected = &latency;
    {
        aura::AsioOutput output;
        check("latency-change fixture prepares original native buffers", output.open(configuration(true),render,&latency,error));
        ++latency.latency;
        check("changed native latency refuses Start", !output.start(error) && output.errorCode() == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
    }
    check("latency refusal releases without native Start", cleanup(latency,false,true) && latency.starts == 0 && latency.setters == 0);
}
void normalRateAdmission()
{
    std::string error;
    for (const auto change : {Change::rate,Change::rateReadFailure})
    {
        const std::string condition = change == Change::rate ? "changed rate" : "unreadable rate";
        Fixture during; during.changeDuringCreate = change; selected = &during;
        {
            aura::AsioOutput output;
            check("normal post-create " + condition + " rejects open before hardware Start",
                !output.open(configuration(false),render,&during,error)
                    && output.errorCode() == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH));
        }
        check("normal post-create " + condition + " disposes and releases without Start or setter",
            cleanup(during,false,true) && during.starts == 0 && during.setters == 0);
        Fixture beforeStart; selected = &beforeStart;
        {
            aura::AsioOutput output;
            const bool opened = output.open(configuration(false),render,&beforeStart,error);
            check("normal pre-Start " + condition + " fixture opens at requested rate",
                opened && output.info().currentRate == 48000);
            beforeStart.change(change);
            check("normal pre-Start " + condition + " refuses hardware Start and signals fault",
                opened && !output.start(error) && output.errorCode() == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH)
                    && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0 && beforeStart.starts == 0);
            check("normal rejected " + condition + " cannot start on a later call", opened && !output.start(error) && beforeStart.starts == 0);
        }
        check("normal pre-Start " + condition + " disposes and releases without Start or setter",
            cleanup(beforeStart,false,true) && beforeStart.starts == 0 && beforeStart.setters == 0);
    }
    Fixture preparingReset; preparingReset.changeDuringCreate = Change::rate;
    preparingReset.resetDuringRateRead = true; selected = &preparingReset;
    {
        aura::AsioOutput output;
        check("normal post-create rate read preserves an earlier reset callback over mismatch",
            !output.open(configuration(false),render,&preparingReset,error) && output.errorCode() == E_ABORT);
    }
    check("normal post-create reset releases without hardware Start or setter",
        cleanup(preparingReset,false,true) && preparingReset.starts == 0 && preparingReset.setters == 0);
    Fixture startingReset; selected = &startingReset;
    {
        aura::AsioOutput output;
        const bool opened = output.open(configuration(false),render,&startingReset,error);
        check("normal pre-Start reset fixture opens unchanged", opened);
        startingReset.change(Change::rate); startingReset.resetDuringRateRead = true;
        check("normal pre-Start rate read preserves an earlier reset callback over mismatch",
            opened && !output.start(error) && output.errorCode() == E_ABORT
                && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0 && startingReset.starts == 0);
    }
    check("normal pre-Start reset releases without hardware Start or setter",
        cleanup(startingReset,false,true) && startingReset.starts == 0 && startingReset.setters == 0);
}
void failureLifetimes()
{
    std::string error; Fixture preparing; preparing.resetDuringCreate = true; selected = &preparing;
    {
        aura::AsioOutput output;
        check("reset during preparation rejects open", !output.open(configuration(true),render,&preparing,error));
        check("preparation reset preserves the actual native E_ABORT cause", output.errorCode() == E_ABORT);
    }
    check("preparation reset disposes without Start or setter", cleanup(preparing,false,true) && preparing.starts == 0 && preparing.setters == 0);
    Fixture missing; missing.nullBuffer = true; selected = &missing;
    {
        aura::AsioOutput output;
        check("null native output buffer rejects open without Start", !output.open(configuration(true),render,&missing,error) && missing.starts == 0);
    }
    check("null buffer refusal still disposes and releases exactly once", cleanup(missing,false,true));
    for (const bool reset : {false,true})
    {
        Fixture s; s.resetDuringStart = reset; if (!reset) s.startResult = ASE_HWMalfunction; selected = &s;
        {
            aura::AsioOutput output;
            check("startup failure fixture prepares", output.open(configuration(true),render,&s,error));
            check("native startup failure cannot report success", !output.start(error) && output.errorCode() == (reset ? E_ABORT : int32_t(ASE_HWMalfunction))
                && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0);
            check("partial Start callback or reset follows real native callback path", s.renders == unsigned(!reset) && canaries(s));
        }
        check("possibly activated failed Start is stopped before dispose/release", cleanup(s,true,true) && s.setters == 0);
    }
    Fixture init; init.initOk = false; selected = &init;
    {
        aura::AsioOutput output;
        check("init failure rejects without native buffers", !output.open(configuration(true),render,&init,error));
    }
    check("init failure releases provider exactly once", cleanup(init,false,false));
    Fixture normal; normal.rate = 44100; selected = &normal;
    {
        aura::AsioOutput output;
        check("explicit manual start still sets requested rate and starts", output.open(configuration(false),render,&normal,error) && normal.rate == 48000
            && normal.setters == 1 && output.start(error));
    }
    check("normal explicit start releases without leaking the active singleton", cleanup(normal,true,true));
    Fixture first, rejected; selected = &first;
    {
        aura::AsioOutput output;
        check("singleton primary owner opens", output.open(configuration(true),render,&first,error));
        selected = &rejected;
        { aura::AsioOutput other; check("second live owner rejects", !other.open(configuration(true),render,&rejected,error)); }
        check("second owner is rejected before provider factory or init", rejected.factories == 0 && rejected.init == 0);
        aura::AsioOutputInfo probe;
        check("probe cannot initialize a provider while another owner has buffers", !aura::AsioOutput::probe(fixtureId,probe,error)
            && rejected.factories == 0 && rejected.init == 0);
        check("rejecting second owner preserves original callback ownership", output.start(error));
        if (first.callbacks.bufferSwitch) first.callbacks.bufferSwitch(0,ASIOTrue);
        check("original callback remains routed after another owner rejection", first.renders == 1 && rejected.renders == 0 && encoded(first));
    }
    check("singleton primary releases once and refused acquisitions own nothing", cleanup(first,true,true)
        && rejected.order.empty() && rejected.releases == 0 && rejected.creates == 0);
    Fixture probing; probing.probeDuringInit = true; selected = &probing;
    aura::AsioOutputInfo info;
    check("quiescent explicit probe still describes the controlled provider", aura::AsioOutput::probe(fixtureId,info,error)
        && info.currentRate == 48000 && info.channels.size() == 2 && info.channels[0].nativeType == ASIOSTInt32LSB24);
    check("probe owns activation through init and rejects nested probe before factory", probing.nestedProbeRejected && cleanup(probing,false,false));
    Fixture releasing; releasing.probeDuringRelease = true; selected = &releasing;
    {
        aura::AsioOutput output;
        check("final Release ownership fixture prepares", output.open(configuration(true),render,&releasing,error));
    }
    check("provider ownership survives callback-pointer clear until Release returns", releasing.nestedProbeRejected && cleanup(releasing,false,true));
}
void beginCallback(Fixture& s, size_t half)
{
    s.expectedHalf = half;
    s.callbackSteps = s.inputStep = s.renderStep = s.readyStep = s.submissionStep = 0;
    s.inputEntered.reset();
    s.renderEntered.reset(); s.submissionEntered.reset();
    s.readyEntered.reset(); s.leaseReleased.reset();
}
bool workerClean(const Fixture& s)
{
    return s.workerExits == 1 && s.exitedThread != 0 && s.ownerCalls && s.waitsOkay
        && (!s.registered || s.reverted);
}
void deferredHalves()
{
    for (const bool supported : {true, false}) for (const size_t half : {size_t(0), size_t(1)})
    {
        Fixture s; selected = &s; s.readyResult = supported ? ASE_OK : ASE_NotPresent;
        s.allowRender.reset(); std::string error;
        {
            aura::AsioOutput output;
            const bool started = output.open(configuration(true),render,&s,error,submitted) && output.start(error);
            check("deferred half fixture opens at unchanged exact native rate", started);
            if (!started) continue;
            beginCallback(s, half);
            Event returned; std::atomic<DWORD> callbackThread{0}; std::atomic<bool> borrowedReturned{true};
            std::thread caller([&]
            {
                callbackThread = GetCurrentThreadId();
                if (half)
                {
                    ASIOTime time{};
                    borrowedReturned = s.callbacks.bufferSwitchTimeInfo(&time,long(half),ASIOFalse) == &time;
                }
                else s.callbacks.bufferSwitch(long(half), ASIOFalse);
                returned.set();
            });
            const bool callbackReturned = returned.wait(), entered = s.renderEntered.wait();
            check("ASIOFalse returns while off-callback Render is parked without native output", callbackReturned && entered
                && borrowedReturned && s.renderThread != callbackThread && s.submissions == 0 && s.readyCalls == 1 && silent(s,0) && silent(s,1));
            s.allowRender.set(); caller.join();
            check("deferred half completes one receipt under the shared lease", s.leaseReleased.wait() && s.renders == 1
                && s.submissions == 1 && s.lastSubmission && s.lastProgrammeFrames == 512 && s.maxConsumers == 1 && output.errorCode() == 0);
            check("deferred exact signed24 words occupy only the indicated native half", encoded(s, half)
                && silent(s,1-half) && canaries(s));
            check("optional outputReady follows native PCM on the same consumer before receipt", s.readyCalls == (supported ? 2u : 1u)
                && s.renderThread == s.submittedThread && (!supported || (s.readyThread == s.renderThread && s.readyPcm))
                && output.info().outputLatencyKnown && output.info().outputLatencyFrames == 128);
            const auto callbacks = s.callbacks;
            output.stop(); const auto stopped = s.buffers;
            callbacks.bufferSwitch(0, ASIOTrue); callbacks.bufferSwitch(1, ASIOFalse);
            check("closed adapter admits no buffer writes or DSP after public Stop", s.buffers == stopped && s.renders == 1 && s.submissions == 1);
        }
        check("deferred worker reverts and joins before owner native cleanup", workerClean(s) && s.registered && s.reverted
            && s.exitedThread == s.renderThread && s.setters == 0 && cleanup(s,true,true));
    }
}
void mixedModes()
{
    using Buffers = decltype(Fixture::buffers);
    std::array<Buffers,3> reference;
    std::string error;
    auto config = configuration(true); config.integerDither = true;
    Fixture direct; direct.checkReadyPcm = false; selected = &direct;
    {
        aura::AsioOutput output;
        const bool started = output.open(config,render,&direct,error,submitted) && output.start(error);
        check("direct dither reference prepares", started);
        if (!started) return;
        for (size_t i = 0; i < reference.size(); ++i)
        {
            beginCallback(direct, i % 2); direct.callbacks.bufferSwitch(long(i % 2), ASIOTrue);
            reference[i] = direct.buffers;
            check("ordinary direct processing and receipt finish inline", direct.renders == i+1 && direct.submissions == i+1
                && direct.renderThread == direct.owner && direct.submittedThread == direct.owner && direct.lastSubmission);
        }
    }
    check("direct reference retains legacy native cleanup", workerClean(direct) && cleanup(direct,true,true));
    Fixture mixed; mixed.checkReadyPcm = false; selected = &mixed;
    {
        aura::AsioOutput output;
        const bool started = output.open(config,render,&mixed,error,submitted) && output.start(error);
        check("mixed direct deferred fixture prepares", started);
        if (!started) return;
        for (size_t i = 0; i < reference.size(); ++i)
        {
            beginCallback(mixed, i % 2);
            mixed.callbacks.bufferSwitch(long(i % 2), i == 1 ? ASIOTrue : ASIOFalse);
            const bool finished = mixed.leaseReleased.wait();
            check("mixed modes preserve one codec dither sequence and exact native halves", finished && mixed.buffers == reference[i]
                && mixed.renders == i+1 && mixed.submissions == i+1 && mixed.maxConsumers == 1 && mixed.lastSubmission);
            check("mixed direct processing stays on the invoking thread", i == 1 ? mixed.renderThread == mixed.owner : mixed.renderThread != mixed.owner);
        }
        check("mixed callbacks have no conversion fault or boundary corruption", output.errorCode() == 0 && output.conversionFailures() == 0 && canaries(mixed));
    }
    check("mixed processing preserves no-setter owner cleanup", workerClean(mixed) && mixed.setters == 0 && cleanup(mixed,true,true));
}
void overlappingCallbacks()
{
    // false/false, false/true, true/false, then an overlap during Submitted.
    for (unsigned scenario = 0; scenario != 4; ++scenario)
    {
        Fixture s; selected = &s; std::string error;
        if (scenario == 3) s.allowSubmission.reset(); else s.allowRender.reset();
        {
            aura::AsioOutput output;
            const bool started = output.open(configuration(true),render,&s,error,submitted) && output.start(error);
            check("overlap fixture prepares", started);
            if (!started) continue;
            beginCallback(s,0);
            std::thread first([&] { s.callbacks.bufferSwitch(0, scenario == 2 ? ASIOTrue : ASIOFalse); });
            const bool parked = scenario == 3 ? s.submissionEntered.wait() : s.renderEntered.wait();
            const auto before = s.buffers;
            s.callbacks.bufferSwitch(scenario == 0 ? 0 : 1, scenario == 1 ? ASIOTrue : ASIOFalse);
            check("overlapping callbacks fault without replacing a half or a task", parked && output.errorCode() == HRESULT_FROM_WIN32(ERROR_BUSY)
                && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0 && s.renders == 1 && s.buffers == before);
            s.allowRender.set(); s.allowSubmission.set(); first.join();
            check("overlap preserves exactly one serialized receipt and first fault", s.leaseReleased.wait() && s.submissions == 1
                && s.maxConsumers == 1 && output.errorCode() == HRESULT_FROM_WIN32(ERROR_BUSY)
                && (scenario == 3 || !s.lastSubmission) && canaries(s));
            // Submitted's argument was already delivered in scenario 3; an
            // asynchronous fault cannot revoke that call retroactively.
            output.stop();
        }
        check("overlap unwinds the native owner and joined worker exactly once", workerClean(s) && s.setters == 0 && cleanup(s,true,true));
    }
}
void deferredBoundaries()
{
    std::string error;
    Fixture starting; selected = &starting; starting.callbackDuringCreate = true; starting.deferredDuringStart = true;
    {
        aura::AsioOutput output;
        const bool started = output.open(configuration(true),render,&starting,error,submitted) && output.start(error);
        check("callbacks during partial create do no work and inline deferred Start is supported", started);
        if (started)
            check("Start's deferred callback completes exact half zero without setters", starting.leaseReleased.wait()
                && starting.renders == 1 && starting.submissions == 1 && encoded(starting) && silent(starting,1) && starting.setters == 0);
    }
    check("Start callback owner cleanup is exact", workerClean(starting) && cleanup(starting,true,true));

    Fixture failed; selected = &failed; failed.deferredDuringStart = true; failed.startResult = ASE_HWMalfunction;
    failed.holdBeforeConsume = true; failed.allowConsume.reset();
    {
        aura::AsioOutput output;
        const bool opened = output.open(configuration(true),render,&failed,error,submitted);
        check("failed deferred Start fixture opens", opened);
        if (opened)
        {
            std::atomic<bool> observed{false};
            std::thread release([&]
            { const bool queued = failed.beforeConsume.wait(); const bool closed = failed.ownerClosed.wait(); observed = queued && closed; failed.allowConsume.set(); });
            const bool started = output.start(error); release.join();
            check("failed native Start cancels its queued callback before returning", !started && observed && failed.renders == 0
                && failed.submissions == 0 && output.errorCode() == int32_t(ASE_HWMalfunction) && canaries(failed));
        }
    }
    check("partially failed Start still stops disposes and releases on owner", workerClean(failed) && cleanup(failed,true,true));

    for (unsigned cause = 0; cause != 4; ++cause)
    {
        Fixture s; selected = &s;
        if (cause == 2) { s.holdBeforeConsume = true; s.allowConsume.reset(); }
        else s.allowRender.reset();
        {
            aura::AsioOutput output;
            const bool started = output.open(configuration(true),render,&s,error,submitted) && output.start(error);
            check("in-flight deferred fault fixture prepares", started);
            if (!started) continue;
            s.callbacks.bufferSwitch(0, ASIOFalse);
            const bool parked = cause == 2 ? s.beforeConsume.wait() : s.renderEntered.wait();
            if (cause == 0) s.callbacks.asioMessage(kAsioResetRequest,0,nullptr,nullptr);
            if (cause == 1) s.callbacks.sampleRateDidChange(96000);
            if (cause == 2)
            {
                ASIOTime time{}; time.timeInfo.flags = kClockSourceChanged;
                check("time-info callback returns the borrowed pointer synchronously", s.callbacks.bufferSwitchTimeInfo(&time,1,ASIOFalse) == &time);
            }
            if (cause == 3) s.callbacks.asioMessage(kAsioLatenciesChanged,0,nullptr,nullptr);
            s.allowRender.set(); s.allowConsume.set();
            check("native change cancels queued or in-flight work with honest receipts", parked && s.leaseReleased.wait() && output.errorCode() == E_ABORT
                && s.renders == (cause == 2 ? 0u : 1u) && s.submissions == (cause == 2 ? 0u : 1u)
                && !s.lastSubmission && s.lastProgrammeFrames == 0 && s.readyCalls == 1 && silent(s,0));
        }
        check("deferred native change retains guarded cleanup and canaries", workerClean(s) && s.setters == 0 && canaries(s) && cleanup(s,true,true));
    }
    Fixture invalid; selected = &invalid;
    {
        aura::AsioOutput output;
        const bool started = output.open(configuration(true),render,&invalid,error,submitted) && output.start(error);
        check("invalid ASIOBool fixture prepares", started);
        if (started)
        {
            invalid.callbacks.bufferSwitch(0,ASIOBool(2));
            check("only exact ASIOTrue and ASIOFalse are admitted", output.errorCode() == E_INVALIDARG && invalid.renders == 0
                && invalid.submissions == 0 && silent(invalid,0) && silent(invalid,1));
        }
    }
    check("invalid callback unwinds without native buffer corruption", workerClean(invalid) && cleanup(invalid,true,true));
}
void stoppingDeferred()
{
    // Queue publication, Render, outputReady, and Submitted are all inside the
    // owner shutdown barrier; the last case already delivered its receipt.
    for (unsigned stage = 0; stage != 4; ++stage)
    {
        Fixture s; selected = &s; s.callbackDuringStop = s.callbackDuringDispose = true;
        if (stage == 0) { s.holdBeforeConsume = true; s.allowConsume.reset(); }
        if (stage == 1) s.allowRender.reset();
        if (stage == 2) s.allowReady.reset();
        if (stage == 3) s.allowSubmission.reset();
        std::string error; ASIOCallbacks saved{};
        {
            aura::AsioOutput output;
            const bool started = output.open(configuration(true),render,&s,error,submitted) && output.start(error);
            check("Stop barrier fixture prepares", started);
            if (!started) continue;
            saved = s.callbacks; saved.bufferSwitch(0,ASIOFalse);
            const bool parked = stage == 0 ? s.beforeConsume.wait() : stage == 1 ? s.renderEntered.wait()
                : stage == 2 ? s.readyEntered.wait() : s.submissionEntered.wait();
            std::atomic<bool> returned{false}, observedBarrier{false};
            std::thread release([&]
            {
                const bool closed = s.ownerClosed.wait();
                observedBarrier = closed && !returned.load() && !s.nativeStopEntered.wait(0);
                s.allowConsume.set(); s.allowRender.set(); s.allowReady.set(); s.allowSubmission.set();
            });
            output.stop(); returned = true; release.join();
            const auto stopped = s.buffers; const auto renders = s.renders.load(), receipts = s.submissions.load();
            saved.bufferSwitch(0,ASIOFalse); saved.bufferSwitch(1,ASIOTrue);
            check("owner closes claims then waits before native Stop and public return", parked && observedBarrier && output.errorCode() == 0
                && s.buffers == stopped && s.renders == renders && s.submissions == receipts && s.consumers == 0 && s.readyActive == 0);
            check("queued Stop consumes no quantum; accepted Render receives exactly once", stage == 0 ? s.renders == 0 && s.submissions == 0
                : s.renders == 1 && s.submissions == 1 && (stage == 3 || !s.lastSubmission));
            output.stop();
        }
        const auto disposed = s.buffers; saved.bufferSwitch(0,ASIOFalse); saved.bufferSwitch(1,ASIOTrue);
        check("worker join precedes dispose and saved callbacks cannot write after destruction", s.buffers == disposed && workerClean(s)
            && s.setters == 0 && canaries(s) && cleanup(s,true,true));
    }
}
void deniedDeferredWorker()
{
    Fixture s; selected = &s; s.workerAdmissionError = ERROR_PRIVILEGE_NOT_HELD; std::string error;
    {
        aura::AsioOutput output;
        const bool started = output.open(configuration(true),render,&s,error,submitted) && output.start(error);
        check("unused denied worker does not refuse a direct-only driver", started && output.errorCode() == 0);
        if (!started) return;
        s.callbacks.bufferSwitch(0,ASIOTrue);
        check("direct PCM remains exact with denied optional MMCSS admission", encoded(s) && s.lastSubmission && s.renderThread == s.owner);
        output.stop();
        check("normal Stop permits unchanged Start without a new driver setter", output.start(error));
        s.callbacks.bufferSwitch(1,ASIOFalse);
        check("actual deferred request exposes admission denial without DSP or fabricated receipt", output.errorCode() == HRESULT_FROM_WIN32(ERROR_PRIVILEGE_NOT_HELD)
            && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0 && s.renders == 1 && s.submissions == 1 && silent(s,1));
    }
    const std::vector<std::string> expected{"init","create","start","stop","start","stop","dispose","release"};
    check("denied worker exits once and native lifecycle remains on owner", workerClean(s) && !s.registered && !s.reverted
        && s.order == expected && s.starts == 2 && s.stops == 2 && s.disposes == 1 && s.releases == 1 && s.setters == 0);
}
aura::AsioOutput::Config duplexConfiguration()
{
    auto config = configuration(false); config.captureInput = true;
    config.inputLeftChannel = 2; config.inputRightChannel = 3; return config;
}
bool inputCanaries(const Fixture& s)
{
    for (const auto& channel : s.inputBuffers) for (const auto& half : channel)
    {
        if (half.size() != 512*s.inputWidth+8) return false;
        for (size_t n = 0; n < 4; ++n)
            if (half[n] != std::byte{0x5a} || half[half.size()-1-n] != std::byte{0x5a}) return false;
    }
    return true;
}
void duplexAdmission()
{
    std::string error;
    Fixture legacy; legacy.inputCount = 4; legacy.rejectInputQueries = true; selected = &legacy;
    aura::AsioOutputInfo info;
    check("default probe does not depend on provider input descriptors", aura::AsioOutput::probe(fixtureId,info,error)
        && info.channels.size() == 2 && info.inputChannels.empty() && !info.inputLatencyKnown && legacy.inputQueries == 0);
    check("default input-independent probe retains exact owner cleanup", cleanup(legacy,false,false));
    Fixture legacyStream; legacyStream.inputCount = 4; legacyStream.rejectInputQueries = true; selected = &legacyStream;
    {
        aura::AsioOutput output;
        check("default output-only open still creates exactly two buffers and ignores inputs",
            output.open(configuration(false),render,&legacyStream,error,submitted) && output.start(error)
                && legacyStream.createdDescriptors == 2 && !legacyStream.createdWithInput && legacyStream.inputQueries == 0
                && output.info().inputChannels.empty() && !output.info().inputLatencyKnown);
    }
    check("output-only stream on an input-capable provider preserves lifecycle", workerClean(legacyStream) && cleanup(legacyStream,true,true));
    Fixture inquiry; inquiry.inputCount = 4; inquiry.inputType = ASIOSTInt16LSB; selected = &inquiry;
    check("explicit duplex probe describes input indices native type and latency", aura::AsioOutput::probeWithInputs(fixtureId,info,error)
        && info.channels.size() == 2 && info.inputChannels.size() == 4 && info.inputChannels[2].index == 2
        && info.inputChannels[2].name == "Input 2" && info.inputChannels[2].nativeType == ASIOSTInt16LSB
        && info.inputLatencyKnown && info.inputLatencyFrames == 96 && inquiry.inputQueries != 0);
    check("input inquiry initializes no buffers or stream and never sets rate", cleanup(inquiry,false,false) && inquiry.setters == 0);

    constexpr std::array<const char*,7> reasons{{"callback without input opt-in","missing input callback","duplicate input pair",
        "out-of-range input pair","output-only reopen guard","unsupported input type","mismatched input stereo types"}};
    for (size_t scenario = 0; scenario < reasons.size(); ++scenario)
    {
        Fixture s; s.inputCount = 4; selected = &s; auto config = duplexConfiguration();
        auto callback = input;
        if (scenario == 0) config.captureInput = false;
        if (scenario == 1) callback = nullptr;
        if (scenario == 2) config.inputRightChannel = config.inputLeftChannel;
        if (scenario == 3) config.inputRightChannel = 4;
        if (scenario == 4) config.reopenGuard = configuration(true).reopenGuard;
        if (scenario == 5) s.inputType = ASIOSTDSDInt8LSB1;
        if (scenario == 6) s.mismatchedInputChannel = 3;
        {
            aura::AsioOutput output;
            check(std::string("duplex admission rejects ")+reasons[scenario], !output.open(config,render,&s,error,submitted,callback)
                && s.creates == 0 && s.starts == 0 && s.inputs == 0 && s.renders == 0 && s.submissions == 0);
        }
        check("duplex admission refusal releases only acquired ownership", s.releases == s.factories && s.disposes == 0 && s.setters == 0 && s.ownerCalls);
    }
    for (unsigned scenario = 0; scenario < 3; ++scenario)
    {
        Fixture s; s.inputCount = 4; selected = &s;
        s.nullInputBuffer = scenario == 0; s.aliasInputOutput = scenario == 1; s.mutateInputDescriptor = scenario == 2;
        {
            aura::AsioOutput output;
            check("duplex refuses null aliased or direction-mutated native input before Start",
                !output.open(duplexConfiguration(),render,&s,error,submitted,input) && s.starts == 0
                && s.inputs == 0 && s.renders == 0 && s.inputBuffers == s.inputAtCreate);
            bool pristineOutputs = true;
            for (const auto& channel : s.buffers) for (const auto& half : channel)
                pristineOutputs &= !half.empty() && std::all_of(half.begin(),half.end(),[](std::byte b) { return b == std::byte{0xa5}; });
            check("invalid duplex allocation is rejected before any output silence can alias input", pristineOutputs);
        }
        check("invalid duplex buffers dispose and release once without setter", cleanup(s,false,true) && s.setters == 0);
    }
}
void duplexConfigurationChanges()
{
    std::string error;
    for (const auto change : {Change::inputType,Change::inputCount,Change::outputCount})
    {
        Fixture s; s.inputCount = 4; s.changeDuringCreate = change; selected = &s;
        {
            aura::AsioOutput output;
            check("duplex rechecks native input format and both channel counts after create", !output.open(duplexConfiguration(),render,&s,error,submitted,input)
                && s.starts == 0 && s.inputs == 0 && s.inputBuffers == s.inputAtCreate);
        }
        check("changed duplex create unwinds all buffers on original owner", cleanup(s,false,true) && s.setters == 0);
    }
    for (unsigned scenario = 0; scenario < 4; ++scenario)
    {
        Fixture s; s.inputCount = 4; selected = &s;
        {
            aura::AsioOutput output;
            const bool opened = output.open(duplexConfiguration(),render,&s,error,submitted,input);
            if (scenario == 0) s.change(Change::inputType);
            if (scenario == 1) s.change(Change::inputCount);
            if (scenario == 2) s.change(Change::geometry);
            if (scenario == 3) ++s.inputLatency;
            check("duplex rechecks input type count buffer geometry and latency before Start", opened && !output.start(error)
                && FAILED(output.errorCode()) && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0
                && s.starts == 0 && s.inputs == 0 && s.renders == 0);
        }
        check("pre-Start duplex change releases without reconfiguring hardware", cleanup(s,false,true) && s.setters == 0 && s.inputBuffers == s.inputAtCreate);
    }
}
void duplexTransfers()
{
    for (const bool deferred : {false,true}) for (const size_t half : {size_t(0),size_t(1)})
    {
        Fixture s; s.inputCount = 4; s.inputType = deferred ? ASIOSTInt16LSB : ASIOSTFloat64LSB;
        s.holdBeforeConsume = deferred; if (deferred) s.allowConsume.reset(); selected = &s; std::string error;
        {
            aura::AsioOutput output;
            const bool started = output.open(duplexConfiguration(),render,&s,error,submitted,input) && output.start(error);
            check("duplex opens one four-descriptor native session with independent input format", started && s.createdDescriptors == 4
                && s.createdInputChannels == std::array<long,2>{2,3} && output.info().inputChannels.size() == 4
                && output.info().inputLatencyKnown && output.info().inputLatencyFrames == 96
                && s.inputBuffers == s.inputAtCreate && inputCanaries(s) && silent(s,0) && silent(s,1));
            if (!started) { s.allowConsume.set(); continue; }
            beginCallback(s,half);
            bool borrowedReturned = true;
            ASIOTime time{};
            if (half)
            {
                borrowedReturned = s.callbacks.bufferSwitchTimeInfo(&time,long(half),deferred ? ASIOFalse : ASIOTrue) == &time;
                time.timeInfo.flags = kClockSourceChanged; // Returned SDK storage must not be borrowed by the worker.
            }
            else s.callbacks.bufferSwitch(long(half),deferred ? ASIOFalse : ASIOTrue);
            if (deferred)
            {
                const bool parked = s.beforeConsume.wait();
                check("deferred duplex returns before decode Input or Render", parked && s.inputs == 0 && s.renders == 0
                    && s.submissions == 0 && s.readyCalls == 1 && borrowedReturned);
                // Deliberate fixture mutation after callback return: a late read
                // of driver input must fail the independent original-value oracle.
                fillNativeInput(s,half,1);
            }
            const auto retainedNative = s.inputBuffers;
            s.allowConsume.set();
            const bool finished = s.leaseReleased.wait();
            check("both native halves deliver the original owned input snapshot", finished && s.inputs == 1 && s.inputMatches
                && s.renders == 1 && s.submissions == 1 && s.lastSubmission && s.maxConsumers == 1
                && s.inputBuffers == retainedNative && inputCanaries(s) && output.errorCode() == 0);
            check("duplex Input Render native-ready and receipt use one ordered consumer", s.callbackOrderOkay
                && s.inputStep == 1 && s.renderStep == 2 && s.readyStep == 3 && s.submissionStep == 4
                && s.inputThread == s.renderThread && s.renderThread == s.readyThread && s.readyThread == s.submittedThread
                && (deferred ? s.inputThread != s.owner : s.inputThread == s.owner)
                && borrowedReturned && encoded(s,half) && silent(s,1-half) && canaries(s));
            const auto callbacks = s.callbacks; output.stop(); const auto stopped = s.buffers;
            callbacks.bufferSwitch(0,ASIOTrue); callbacks.bufferSwitch(1,ASIOFalse);
            check("duplex public Stop rejects saved callbacks without reading or changing input", s.inputs == 1 && s.renders == 1
                && s.submissions == 1 && s.buffers == stopped && s.inputBuffers == retainedNative);
        }
        check("duplex snapshot consumer joins before native buffer cleanup", workerClean(s) && cleanup(s,true,true) && s.setters == 0);
    }
}
void duplexInputFaults()
{
    for (unsigned scenario = 0; scenario < 3; ++scenario)
    {
        Fixture s; s.inputCount = 4;
        s.inputType = scenario == 2 ? ASIOSTInt32LSB24 : ASIOSTFloat32LSB;
        selected = &s; std::string error;
        {
            aura::AsioOutput output;
            const bool started = output.open(duplexConfiguration(),render,&s,error,submitted,input) && output.start(error);
            check("duplex input fault fixture starts with a real successful native buffer", started);
            if (!started) continue;
            beginCallback(s,0); s.callbacks.bufferSwitch(0,ASIOTrue);
            const bool initial = s.inputs == 1 && s.renders == 1 && s.submissions == 1 && s.lastSubmission && encoded(s,0);
            if (scenario == 0) s.inputOk = false;
            else writeNativeWord(s.inputBuffers[1][0].data()+4+511*s.inputWidth,
                scenario == 1 ? uint64_t(0x7fc00000) : uint64_t(0x00800000),s.inputWidth);
            const auto retainedNative = s.inputBuffers;
            beginCallback(s,0); s.callbacks.bufferSwitch(0,ASIOTrue);
            check("Input refusal or malformed native PCM silences only output with one failed receipt", initial
                && FAILED(output.errorCode()) && WaitForSingleObject(output.faultEvent(),0) == WAIT_OBJECT_0
                && s.inputs == (scenario == 0 ? 2u : 1u) && s.renders == 1 && s.submissions == 2 && !s.lastSubmission
                && s.consumers == 0 && s.inputActive == 0 && s.readyCalls == 2 && silent(s,0)
                && s.inputBuffers == retainedNative && inputCanaries(s) && canaries(s));
            check("native decode failure is counted separately from Input callback refusal", output.conversionFailures() == (scenario == 0 ? 0u : 1u));
        }
        check("duplex input fault keeps the established owner stop dispose order", workerClean(s) && cleanup(s,true,true) && s.setters == 0);
    }
    for (const bool invalidIndex : {false,true})
    {
        Fixture s; s.inputCount = 4; selected = &s; std::string error;
        {
            aura::AsioOutput output;
            const bool started = output.open(duplexConfiguration(),render,&s,error,submitted,input) && output.start(error);
            if (started) s.callbacks.bufferSwitch(invalidIndex ? 2 : 0,invalidIndex ? ASIOTrue : ASIOBool(2));
            check("invalid duplex half or ASIOBool cannot read input or create receipt", started && output.errorCode() == E_INVALIDARG
                && s.inputs == 0 && s.renders == 0 && s.submissions == 0 && s.inputBuffers == s.inputAtCreate && silent(s,0) && silent(s,1));
        }
        check("invalid duplex callback preserves native ownership cleanup", workerClean(s) && cleanup(s,true,true));
    }
}
void duplexBusyAndStop()
{
    std::string error;
    Fixture busy; busy.inputCount = 4; busy.allowInput.reset(); selected = &busy;
    {
        aura::AsioOutput output;
        const bool started = output.open(duplexConfiguration(),render,&busy,error,submitted,input) && output.start(error);
        check("duplex BUSY fixture starts", started);
        if (started)
        {
            beginCallback(busy,0); busy.callbacks.bufferSwitch(0,ASIOFalse);
            const bool parked = busy.inputEntered.wait();
            fillNativeInput(busy,1,1); const auto retainedNative = busy.inputBuffers; const auto retainedOutput = busy.buffers;
            busy.callbacks.bufferSwitch(1,ASIOTrue);
            check("duplex BUSY rejects a second input job without modifying active callback view", parked
                && output.errorCode() == HRESULT_FROM_WIN32(ERROR_BUSY) && busy.inputs == 1 && busy.renders == 0
                && busy.submissions == 0 && busy.buffers == retainedOutput && busy.inputBuffers == retainedNative);
            busy.allowInput.set();
            check("in-flight Input keeps its original view and receives one failed native receipt", busy.leaseReleased.wait()
                && busy.inputMatches && busy.inputs == 1 && busy.renders == 0 && busy.submissions == 1 && !busy.lastSubmission
                && busy.inputActive == 0 && busy.inputBuffers == retainedNative && output.errorCode() == HRESULT_FROM_WIN32(ERROR_BUSY));
        }
        busy.allowInput.set();
    }
    check("duplex overlap retains joined owner cleanup", workerClean(busy) && cleanup(busy,true,true));
    for (const bool duringInput : {false,true})
    {
        Fixture s; s.inputCount = 4; s.callbackDuringStop = s.callbackDuringDispose = true;
        s.holdBeforeConsume = !duringInput;
        if (duringInput) s.allowInput.reset(); else s.allowConsume.reset();
        selected = &s;
        ASIOCallbacks saved{};
        {
            aura::AsioOutput output;
            const bool started = output.open(duplexConfiguration(),render,&s,error,submitted,input) && output.start(error);
            check("duplex Stop boundary fixture starts", started);
            if (!started) { s.allowInput.set(); s.allowConsume.set(); continue; }
            beginCallback(s,0); saved = s.callbacks; saved.bufferSwitch(0,ASIOFalse);
            const bool parked = duringInput ? s.inputEntered.wait() : s.beforeConsume.wait();
            std::atomic<bool> returned{false}, observedBarrier{false};
            std::thread release([&]
            {
                const bool closed = s.ownerClosed.wait();
                observedBarrier = closed && !returned.load() && !s.nativeStopEntered.wait(0);
                s.allowInput.set(); s.allowConsume.set();
            });
            output.stop(); returned = true; release.join();
            const auto stopped = s.buffers;
            saved.bufferSwitch(0,ASIOTrue); saved.bufferSwitch(1,ASIOFalse);
            check("duplex Stop waits for queued or active Input before native stop", parked && observedBarrier
                && s.inputs == unsigned(duringInput) && s.renders == 0 && s.submissions == unsigned(duringInput)
                && !s.lastSubmission && s.inputActive == 0 && s.inputBuffers == s.inputAtCreate
                && s.buffers == stopped && output.errorCode() == 0);
        }
        const auto retainedNative = s.inputBuffers; const auto retainedOutput = s.buffers;
        saved.bufferSwitch(0,ASIOFalse); saved.bufferSwitch(1,ASIOTrue);
        check("duplex worker joins before dispose and saved callbacks remain closed", workerClean(s) && cleanup(s,true,true)
            && s.inputBuffers == retainedNative && s.buffers == retainedOutput && inputCanaries(s) && s.setters == 0);
    }
}
}
namespace aura::test
{
AsioDeferredHooks asioDeferredHooks(void* context) noexcept
{
    auto& s = *static_cast<Fixture*>(context); s.hooksCaptured = true;
    return {s.workerAdmissionError, s.holdBeforeConsume ? s.beforeConsume.handle : nullptr,
        s.holdBeforeConsume ? s.allowConsume.handle : nullptr, s.ownerClosed.handle, s.leaseReleased.handle,
        [](void* opaque, DWORD thread, bool registered, bool reverted) noexcept
        {
            auto& fixture = *static_cast<Fixture*>(opaque);
            fixture.exitedThread = thread; fixture.registered = registered; fixture.reverted = reverted; ++fixture.workerExits;
        }};
}
bool createAsioDriver(const std::wstring& id, IASIO*& driver, std::string& error)
{
    driver = nullptr;
    if (!selected || id != fixtureId) { error = "Only the controlled in-process fixture is available."; return false; }
    ++selected->factories; driver = new Driver(*selected); return true;
}
}
int main()
{
    unchangedReopen(); changedConfiguration(); normalRateAdmission(); failureLifetimes();
    deferredHalves(); mixedModes(); overlappingCallbacks(); deferredBoundaries(); stoppingDeferred(); deniedDeferredWorker(); selected = nullptr;
    duplexAdmission(); duplexConfigurationChanges(); duplexTransfers(); duplexInputFaults(); duplexBusyAndStop(); selected = nullptr;
    std::cout << "{\"checks\":" << checks << ",\"failed\":" << failures
        << ",\"claimLimit\":\"Production adapter with controlled IASIO creation and bounded direct/deferred concurrency fixtures; no registered driver, physical stream, timing deadline, vendor recovery or long-run qualification.\"}\n";
    return failures ? 1 : 0;
}
